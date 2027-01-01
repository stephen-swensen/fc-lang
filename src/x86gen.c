/* x86gen.c: the native x86-64 backend.
 *
 * An alternative to the C emitter for fast development builds. It walks the
 * same typed, monomorphized AST that codegen.c walks and emits x86-64 machine
 * code for System V, position-independent, as an ELF relocatable object
 * (through x86asm.c), which elflink.c links into an executable, or the C
 * compiler links (`fcc --native -c`, then `cc out.o`). No assembly text is
 * written and no assembler runs. It does not optimize across expressions;
 * its job is to mean exactly what the emitted C means, quickly. Within an
 * expression it takes the short forms: see "Leaves" (operands that take no
 * code), "Holds", cond_jump (branching on the flags), gen_divmod_const and
 * arg_at_call. Across a function it keeps locals in registers: see
 * "Register locals".
 *
 * Value model. Every expression leaves its value in a fixed place:
 *   - an integer, bool, enum, pointer or null-sentinel option: %rax, sign- or
 *     zero-extended to 64 bits by its type (the canonical form, kept by every
 *     operation, so widening is free and compares run at 64 bits);
 *   - f32/f64: %xmm0;
 *   - any aggregate (struct, union, tuple, slice, option, result, function
 *     value): %rax holds the address of the value. The storage is either the
 *     expression's own lvalue or a temporary in the frame.
 * Values in memory are stored at their natural width; loads extend.
 *
 * Frame. %rbp-based. Every local binding and parameter that is not kept in
 * a register, and every temporary, has a slot at a fixed negative offset, as
 * do the callee-saved registers the function uses. Temporaries are never
 * reused within a function (monotonic allocation), except the 8-byte spill
 * slots that hold a scalar operand while its sibling is evaluated (when the
 * sibling is not a leaf and may call), which nest strictly and so are
 * reused by depth. Nothing is pushed: %rsp stays 16-byte aligned throughout
 * a body, which keeps calls and `alloca` simple.
 *
 * Calls use the System V ABI everywhere, FC to FC included, so FC functions
 * are callable from C and the debugger. A call in tail position is a jump
 * when nothing in the current frame can be referenced by the callee. */

/* mkdtemp(), mkstemp() and st_mtim under -std=c11. Must precede every #include. */
#define _DEFAULT_SOURCE

#include "builtin.h"
#include "x86gen.h"
#include "diag.h"

#if !defined(__linux__) || !defined(__x86_64__)

/* The objects are ELF, the calls name the Linux C library's symbols, and the
 * C header shim runs through /bin/sh, so the backend is built only on Linux
 * x86-64. Elsewhere the rest of fcc is unaffected and --native is an error. */
void x86gen_emit(Program *prog, Obj *obj, MonoTable *mono,
                 Arena *arena, InternTable *intern, SymbolTable *symtab,
                 const char *const *include_dirs, int ninclude_dirs, bool backtraces,
                 bool debug) {
    (void)prog; (void)obj; (void)mono; (void)arena; (void)intern; (void)symtab;
    (void)include_dirs; (void)ninclude_dirs; (void)backtraces; (void)debug;
    diag_error_simple("--native is supported only on Linux x86-64");
}

void x86gen_emit_unit(Program *prog, Obj *obj, MonoTable *mono,
                      Arena *arena, InternTable *intern, SymbolTable *symtab,
                      const char *const *include_dirs, int ninclude_dirs, X86Unit *unit) {
    (void)prog; (void)obj; (void)mono; (void)arena; (void)intern; (void)symtab;
    (void)include_dirs; (void)ninclude_dirs; (void)unit;
    diag_error_simple("--interactive is supported only on Linux x86-64");
}

#else /* Linux x86-64: the backend */

#include "x86asm.h"
#include "facts.h"
#include "gdb_printers.h"       /* generated from gdb_printers.py */
#include <inttypes.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

/* ================================================================
 * Text buffers (C sources for the probe and shim, format strings) and
 * the code buffers
 * ================================================================ */

typedef struct { char *p; size_t len, cap; } Buf;

static void buf_grow(Buf *b, size_t need) {
    if (b->len + need + 1 <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 65536;
    while (nc < b->len + need + 1) nc *= 2;
    b->p = xrealloc(b->p, nc);
    b->cap = nc;
}

static void buf_put(Buf *b, const char *s, size_t n) {
    buf_grow(b, n);
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void buf_puts(Buf *b, const char *s) { buf_put(b, s, strlen(s)); }

static void buf_vprintf(Buf *b, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    buf_grow(b, 128);
    int n = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    if (n >= 0 && (size_t)n >= b->cap - b->len) {
        buf_grow(b, (size_t)n);
        vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap2);
    }
    if (n > 0) b->len += (size_t)n;
    va_end(ap2);
}

static void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    buf_vprintf(b, fmt, ap);
    va_end(ap);
}

static void buf_free(Buf *b) { free(b->p); b->p = NULL; b->len = b->cap = 0; }

static Code *g_cur;         /* where instructions go */
static Code g_fnbody;       /* the body of the function being emitted */
static Code g_cold;         /* its out-of-line failure paths */
static Code g_text;         /* finished functions */

/* The instructions by their AT&T mnemonics, operands in AT&T order (source
 * first), into the current buffer. */
#define movq(s, d)      x_mov(g_cur, 8, s, d)
#define movl(s, d)      x_mov(g_cur, 4, s, d)
#define movw(s, d)      x_mov(g_cur, 2, s, d)
#define movb(s, d)      x_mov(g_cur, 1, s, d)
#define movd(s, d)      x_mov(g_cur, 4, s, d)
#define movabsq(v, d)   x_movabs(g_cur, v, d)
#define leaq(s, d)      x_lea(g_cur, s, d)
#define addq(s, d)      x_alu(g_cur, ALU_ADD, 8, s, d)
#define addl(s, d)      x_alu(g_cur, ALU_ADD, 4, s, d)
#define subq(s, d)      x_alu(g_cur, ALU_SUB, 8, s, d)
#define andq(s, d)      x_alu(g_cur, ALU_AND, 8, s, d)
#define andl(s, d)      x_alu(g_cur, ALU_AND, 4, s, d)
#define andb(s, d)      x_alu(g_cur, ALU_AND, 1, s, d)
#define orq(s, d)       x_alu(g_cur, ALU_OR, 8, s, d)
#define orb(s, d)       x_alu(g_cur, ALU_OR, 1, s, d)
#define xorq(s, d)      x_alu(g_cur, ALU_XOR, 8, s, d)
#define xorl(s, d)      x_alu(g_cur, ALU_XOR, 4, s, d)
#define cmpq(s, d)      x_alu(g_cur, ALU_CMP, 8, s, d)
#define cmpl(s, d)      x_alu(g_cur, ALU_CMP, 4, s, d)
#define cmpb(s, d)      x_alu(g_cur, ALU_CMP, 1, s, d)
#define testq(s, d)     x_test(g_cur, 8, s, d)
#define testl(s, d)     x_test(g_cur, 4, s, d)
#define testb(s, d)     x_test(g_cur, 1, s, d)
#define imulq(s, d)     x_imul(g_cur, 8, s, d)
#define imulq3(v, s, d) x_imul3(g_cur, 8, v, s, d)
#define shlq(n, d)      x_shift(g_cur, SH_SHL, 8, n, d)
#define shrq(n, d)      x_shift(g_cur, SH_SHR, 8, n, d)
#define sarq(n, d)      x_shift(g_cur, SH_SAR, 8, n, d)
#define negq(d)         x_unary(g_cur, UN_NEG, 8, d)
#define notq(d)         x_unary(g_cur, UN_NOT, 8, d)
#define incq(d)         x_unary(g_cur, UN_INC, 8, d)
#define mulq(d)         x_unary(g_cur, UN_MUL, 8, d)
#define divq(d)         x_unary(g_cur, UN_DIV, 8, d)
#define idivq(d)        x_unary(g_cur, UN_IDIV, 8, d)
#define movzbl(s, d)    x_movx(g_cur, 1, 4, false, s, d)
#define movzwl(s, d)    x_movx(g_cur, 2, 4, false, s, d)
#define movsbq(s, d)    x_movx(g_cur, 1, 8, true, s, d)
#define movswq(s, d)    x_movx(g_cur, 2, 8, true, s, d)
#define movslq(s, d)    x_movx(g_cur, 4, 8, true, s, d)
#define setcc(cc, d)    x_setcc(g_cur, cc, d)
#define cmovq(cc, s, d) x_cmov(g_cur, cc, 8, s, d)
#define btcq(n, d)      x_btc(g_cur, 8, n, d)
#define sse(op, s, d)   x_sse(g_cur, op, s, d)
#define movss(s, d)     sse(SSE_MOVSS, s, d)
#define movsd(s, d)     sse(SSE_MOVSD, s, d)
#define movaps(s, d)    sse(SSE_MOVAPS, s, d)
#define xorps(s, d)     sse(SSE_XORPS, s, d)
#define addss(s, d)     sse(SSE_ADDSS, s, d)
#define addsd(s, d)     sse(SSE_ADDSD, s, d)
#define subsd(s, d)     sse(SSE_SUBSD, s, d)
#define ucomisd(s, d)   sse(SSE_UCOMISD, s, d)
#define ucomiss(s, d)   sse(SSE_UCOMISS, s, d)
#define cvtss2sd(s, d)  sse(SSE_CVTSS2SD, s, d)
#define cvtsd2ss(s, d)  sse(SSE_CVTSD2SS, s, d)
#define cvttsd2siq(s, d) sse(SSE_CVTTSD2SIQ, s, d)
#define cvtsi2sdq(s, d) sse(SSE_CVTSI2SDQ, s, d)
#define cvtsi2ssq(s, d) sse(SSE_CVTSI2SSQ, s, d)
#define cqo()           x_op0(g_cur, OP_CQO)
#define leave()         x_op0(g_cur, OP_LEAVE)
#define mfence()        x_op0(g_cur, OP_MFENCE)
#define rep_movsb()     x_op0(g_cur, OP_REP_MOVSB)
#define rep_stosb()     x_op0(g_cur, OP_REP_STOSB)
#define jcc(cc, l)      x_jcc(g_cur, cc, l)
#define jmp_sym(name)   (x_jmp(g_cur, asm_sym(name)), g_unreached = g_cur)
#define jmp_plt(name)   (x_jmp_plt(g_cur, asm_sym(name)), g_unreached = g_cur)
#define jmp_ind(t)      (x_jmp_ind(g_cur, t), g_unreached = g_cur)
#define call_sym(name)  x_call(g_cur, asm_sym(name), false)
#define call_plt(name)  x_call(g_cur, asm_sym(name), true)
#define call_ind(t)     x_call_ind(g_cur, t)

/* The buffer whose end control cannot reach: after an unconditional jump,
 * until the next label. A jump there would never run, so none is emitted
 * (a branch whose body ends in break or return, say, needs no jump past
 * the else). */
static Code *g_unreached;

static int new_label(void) { return asm_label(); }

static void label(int l) {
    x_label(g_cur, l);
    if (g_unreached == g_cur) g_unreached = NULL;
}

static void jmp(int l) {
    if (g_unreached == g_cur) return;
    x_jmp(g_cur, l);
    g_unreached = g_cur;
}

/* `off(%rbp)`: a frame slot. */
static Opnd fp(int32_t off) { return M(RBP, off); }

/* ================================================================
 * Context and the type helpers shared in spirit with codegen.c
 * ================================================================ */

typedef struct {
    const char **var_names;
    Type **concrete;
    int count;
} SubstCtx;

static int g_fn_serial;             /* counts the functions generated in this unit */
static SubstCtx *g_subst = NULL;
static const char *g_lambda_suffix = NULL;
static MonoTable *g_mono = NULL;
static Arena *g_arena = NULL;
static InternTable *g_intern = NULL;
static SymbolTable *g_symtab = NULL;
static bool g_backtraces;           /* --backtraces: a failure prints the FC call stack */
static bool g_debug;                /* -g: debug information (see "Debug information") */

static void enter_instance(MonoInstance *inst, SubstCtx *subst) {
    *subst = (SubstCtx){ inst->type_param_names, inst->type_args, inst->type_param_count };
    g_subst = subst;
    g_lambda_suffix = inst->mangled_name;
}

static void leave_instance(void) {
    g_subst = NULL;
    g_lambda_suffix = NULL;
}

static void internal_error(SrcLoc loc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = str_vsprintf(fmt, ap);
    va_end(ap);
    diag_error(loc, "native backend: %s", msg);
    free(msg);
}

/* ---- Stack guard ----
 * The emitter needs more stack for each level than the front end, so it can
 * run low on an expression that passed there. The walks stop with an error
 * then; g_too_deep makes every walk return at once. */

static bool g_too_deep;

/* Whether the walk must stop at e: the stack is low (reported once, at e), or
 * was earlier. */
static bool stack_exhausted(Expr *e) {
    if (g_too_deep) return true;
    if (!diag_stack_low()) return false;
    g_too_deep = true;
    diag_error(e->loc, "native backend: expression nested too deeply to compile; "
                       "split it into smaller parts, for example with let bindings");
    return true;
}

static Type *subst_lookup(const char *name) {
    if (!g_subst) return NULL;
    for (int i = 0; i < g_subst->count; i++)
        if (g_subst->var_names[i] == name) return g_subst->concrete[i];
    return NULL;
}

static Type *subst_resolve(Type *t) {
    Type *bound = (t && t->kind == TYPE_TYPE_VAR) ? subst_lookup(t->type_var.name) : NULL;
    return bound ? bound : t;
}

static Type *instance_type(Type *t) {
    if (!g_subst || !t || !type_contains_type_var(t)) return t;
    t = type_substitute(g_arena, t, g_subst->var_names, g_subst->concrete, g_subst->count);
    if (!type_contains_type_var(t))
        mono_resolve_type_names(g_mono, g_arena, g_intern, t);
    return t;
}

static const char *stub_instance_name(Type *t) {
    return mangle_generic_name(g_intern, instance_base_name(t),
                               t->stub.type_args, t->stub.type_arg_count);
}

static Type *resolve_struct_stub(Type *t) {
    if (!g_symtab || !t) return t;
    if (t->kind == TYPE_STUB) {
        if (t->stub.type_arg_count > 0 && !type_contains_type_var(t)) {
            const char *mangled = stub_instance_name(t);
            MonoInstance *mi = mono_find(g_mono, mangled);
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
        if (mi && mi->concrete_type) return mi->concrete_type;
    }
    return t;
}

static const char *generic_instance_c_name(Type *t) {
    const char *stored; Type **targs; int tac;
    if (t->kind == TYPE_STRUCT) {
        stored = t->struc.name; targs = t->struc.type_args; tac = t->struc.type_arg_count;
    } else if (t->kind == TYPE_UNION) {
        stored = t->unio.name; targs = t->unio.type_args; tac = t->unio.type_arg_count;
    } else return NULL;
    if (tac <= 0 || !targs) return stored;
    for (int i = 0; i < tac; i++)
        if (!targs[i] || type_contains_type_var(targs[i])) return stored;
    char *m = mangle_type_name(t);
    const char *r = intern_cstr(g_intern, m);
    free(m);
    return r;
}

/* The concrete type of `t` where it is used: type variables bound, stubs
 * resolved, and a generic struct or union instance replaced by its private
 * concrete type from the mono table (whose fields are concrete). */
static Type *conc(Type *t) {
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

static bool is_null_sentinel(Type *opt) {
    opt = conc(opt);
    if (!opt || opt->kind != TYPE_OPTION) return false;
    return option_inner_is_null_sentinel(conc(opt->option.inner));
}

static bool needs_eq_func(Type *t) {
    t = conc(t);
    return !is_null_sentinel(t) && type_needs_eq_func(t);
}

static bool needs_cmp_func(Type *t) {
    t = conc(t);
    return !is_null_sentinel(t) && type_needs_cmp_func(t);
}

/* Whether binary operator `op` on operands of type `t` calls a helper: the
 * type's equality or its order. */
static bool op_calls_eq(int op, Type *t) {
    return (op == TOK_EQEQ || op == TOK_BANGEQ) && needs_eq_func(t);
}

static bool op_calls_cmp(int op, Type *t) {
    switch (op) {
    case TOK_LT: case TOK_GT: case TOK_LTEQ: case TOK_GTEQ: case TOK_COMPARE:
        return needs_cmp_func(t);
    default:
        return false;
    }
}

static int64_t fixarr_size(Type *t) {
    if (!t || t->kind != TYPE_FIXED_ARRAY) return 0;
    if (!t->fixed_array.size_ref) return t->fixed_array.size;
    Type *r = subst_resolve(t->fixed_array.size_ref);
    if (r && r->kind == TYPE_CONST_INT) return r->const_int.value;
    if (g_subst && r) {
        int64_t v;
        if (const_type_eval(r, g_subst->var_names, g_subst->concrete, g_subst->count, &v))
            return v;
        SrcLoc loc = {0};
        const char *msg = const_eval_take_error(&loc);
        internal_error(loc, "fixed array size did not evaluate (%s)", msg ? msg : "not a constant");
    }
    return t->fixed_array.size;
}

/* The length of a slice literal in the instance being generated. */
static int64_t literal_len(const Expr *e) {
    int64_t n;
    if (slice_literal_len(e, g_subst ? g_subst->var_names : NULL,
                          g_subst ? g_subst->concrete : NULL, g_subst ? g_subst->count : 0, &n))
        return n;
    internal_error(e->loc, "a slice literal's length did not evaluate");
    return 0;
}

static Expr *widen_for_instance(Expr **slot, Type *target) {
    if (!g_subst || !target) return NULL;
    Expr *operand = *slot;
    Type *from = subst_resolve(operand->type);
    target = subst_resolve(target);
    if (!from || type_eq(from, target) || !type_is_numeric(from) || !type_is_numeric(target))
        return NULL;
    Expr *cast = arena_alloc(g_arena, sizeof(Expr));
    memset(cast, 0, sizeof *cast);
    cast->kind = EXPR_CAST;
    cast->loc = operand->loc;
    cast->type = target;
    cast->prov = operand->prov;
    cast->cast.target = target;
    cast->cast.operand = operand;
    *slot = cast;
    return operand;
}

static const char *lambda_c_name(Expr *lam) {
    if (!g_lambda_suffix) return lam->func.lifted_name;
    return arena_sprintf(g_arena, "%s__%s", lam->func.lifted_name, g_lambda_suffix);
}

static const Decl *extern_decl_of(const Symbol *s) {
    return s && s->decl && s->decl->kind == DECL_EXTERN ? s->decl : NULL;
}

/* The C name of the instance of generic function `sym` that `type_args` make
 * in the instance being emitted. Monomorphization registered every instance
 * before emission began, so this is a lookup. */
static const char *instance_fn_name(const Symbol *sym, Type **type_args, int count, SrcLoc loc) {
    const char *name = mono_fn_name(g_arena, g_intern, sym, type_args, count,
                                    g_subst ? g_subst->var_names : NULL,
                                    g_subst ? g_subst->concrete : NULL,
                                    g_subst ? g_subst->count : 0);
    if (!mono_find(g_mono, name))
        internal_error(loc, "generic instance '%s' was not discovered", name);
    return name;
}

/* The C name of the instance an EXPR_FN_INST names. */
static const char *fn_inst_c_name(const Expr *e) {
    return e->fn_inst.mangled_name ? e->fn_inst.mangled_name
         : instance_fn_name(e->fn_inst.sym, e->fn_inst.type_args, e->fn_inst.type_arg_count, e->loc);
}

/* The code symbol behind a static function value: a lambda's or FC
 * function's symbol, or an extern's C symbol (*is_extern). */
static const char *static_fn_sym(const Expr *e, bool *is_extern) {
    const Expr *t = fn_static_target(e);
    *is_extern = false;
    const Decl *ext = NULL;
    switch (t ? t->kind : EXPR_ERROR) {
    case EXPR_FUNC:
        return lambda_c_name((Expr *)t);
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

static Type *union_variant_payload(Type *u, const char *variant) {
    u = conc(u);
    if (!u || u->kind != TYPE_UNION) return NULL;
    for (int v = 0; v < u->unio.variant_count; v++) {
        if (u->unio.variants[v].name != variant) continue;
        Type *payload = u->unio.variants[v].payload;
        if (payload && g_subst)
            payload = type_substitute(g_arena, payload, g_subst->var_names,
                                      g_subst->concrete, g_subst->count);
        return payload;
    }
    return NULL;
}

static int union_variant_index(Type *u, const char *variant) {
    u = conc(u);
    if (!u || u->kind != TYPE_UNION) return 0;
    for (int v = 0; v < u->unio.variant_count; v++)
        if (u->unio.variants[v].name == variant) return v;
    return 0;
}

static bool type_valueless(Type *t) {
    return !t || t->kind == TYPE_VOID || t->kind == TYPE_NEVER;
}

/* ================================================================
 * Value kinds and data layout (C rules for x86-64 System V)
 * ================================================================ */

typedef enum { VK_VOID, VK_INT, VK_FLOAT, VK_AGG } ValKind;

/* A bit-layout struct is its backing integer; other types are themselves. */
static Type *bits_as_int(Type *t) {
    return t && t->kind == TYPE_STRUCT && t->struc.bits_repr ? t->struc.bits_repr : t;
}

static ValKind val_kind(Type *t) {
    t = bits_as_int(conc(t));
    if (!t) return VK_VOID;
    switch (t->kind) {
    case TYPE_VOID: case TYPE_NEVER: case TYPE_UNRESOLVED:
        return VK_VOID;
    case TYPE_INT8: case TYPE_INT16: case TYPE_INT32: case TYPE_INT64:
    case TYPE_UINT8: case TYPE_UINT16: case TYPE_UINT32: case TYPE_UINT64:
    case TYPE_ISIZE: case TYPE_USIZE: case TYPE_BOOL: case TYPE_ENUM:
    case TYPE_POINTER: case TYPE_ANY_PTR: case TYPE_C_FUNC:
        return VK_INT;
    case TYPE_FLOAT32: case TYPE_FLOAT64:
        return VK_FLOAT;
    case TYPE_OPTION:
        return is_null_sentinel(t) ? VK_INT : VK_AGG;
    default:
        return VK_AGG;
    }
}

/* Width in bytes and signedness of a VK_INT type. */
static int int_width(Type *t) {
    t = bits_as_int(conc(t));
    switch (t->kind) {
    case TYPE_INT8: case TYPE_UINT8: case TYPE_BOOL: return 1;
    case TYPE_INT16: case TYPE_UINT16: return 2;
    case TYPE_INT32: case TYPE_UINT32: return 4;
    case TYPE_ENUM: return int_width(t->enu.repr ? t->enu.repr : type_int32());
    default: return 8;
    }
}

static bool int_signed(Type *t) {
    t = bits_as_int(conc(t));
    if (t->kind == TYPE_ENUM) t = t->enu.repr ? t->enu.repr : type_int32();
    switch (t->kind) {
    case TYPE_INT8: case TYPE_INT16: case TYPE_INT32: case TYPE_INT64: case TYPE_ISIZE:
        return true;
    default:
        return false;
    }
}

static bool is_f32(Type *t) { t = conc(t); return t && t->kind == TYPE_FLOAT32; }

static int64_t align_up(int64_t v, int64_t a) { return a <= 1 ? v : (v + a - 1) / a * a; }

/* How an extern struct's field sits in the C layout, when it is not simply
 * a value of its FC type at a byte offset: a bit field, or a member whose C
 * width differs from the FC type's (loads and stores convert). */
typedef struct {
    bool special;
    bool is_bit;
    int64_t csize;          /* plain member: its C size */
    bool csigned;           /* the C member is signed */
    int64_t bit_off;        /* bit field: first bit, from the struct start */
    int64_t bit_width;
    int64_t ssize;          /* the struct's size */
} ExtField;

typedef struct {
    int64_t size, align;
    int n;
    int64_t *off;
    Type **ftype;
    const char **fname;
    ExtField *ext;          /* extern structs: per field, else NULL */
    int64_t payload_off;    /* tagged unions: where the payload starts */
} Layout;

static HMap g_layouts;
static void ty_layout(Type *t, int64_t *size, int64_t *align);

static int64_t ty_size(Type *t) { int64_t s, a; ty_layout(t, &s, &a); return s; }
static int64_t ty_align(Type *t) { int64_t s, a; ty_layout(t, &s, &a); return a; }

/* Probed C layouts of extern structs, keyed by C tag: filled from the header
 * probe. Absent: the declared fields are laid out by the C rules. */
typedef struct { const char *name; int64_t off; bool scanned; int64_t csize; bool csigned;
                 int64_t bit_off, bit_width; } ProbedField;
typedef struct { int64_t size, align; int n, cap; ProbedField *f; } ProbedLayout;
static HMap g_probed_layouts;

static const char *agg_key(Type *t) {
    if (t->kind == TYPE_STRUCT) {
        if (t->struc.c_name && !t->struc.is_tuple) return t->struc.c_name;
        if (t->struc.is_tuple)
            return t->struc.name ? t->struc.name
                : tuple_canonical_name(g_intern, t->struc.fields, t->struc.field_count);
        return generic_instance_c_name(t);
    }
    return generic_instance_c_name(t);
}

static Layout *agg_layout(Type *t) {
    t = conc(t);
    const char *key = agg_key(t);
    size_t klen = strlen(key);
    /* Unions and structs live in separate C namespaces only for extern
     * tags; prefix the kind to keep them apart. */
    char *k2 = str_sprintf("%c:%s", t->kind == TYPE_UNION ? 'U' :
                           (t->struc.is_c_union ? 'C' : 'S'), key);
    klen = strlen(k2);
    HEnt *he = hmap_get(&g_layouts, k2, klen);
    if (he) { free(k2); return he->ptr; }
    Layout *L = arena_alloc(g_arena, sizeof(Layout));
    memset(L, 0, sizeof *L);
    if (t->kind == TYPE_UNION) {
        int n = t->unio.variant_count;
        L->n = n;
        L->ftype = arena_alloc(g_arena, sizeof(Type*) * (size_t)(n ? n : 1));
        L->fname = arena_alloc(g_arena, sizeof(char*) * (size_t)(n ? n : 1));
        L->off = arena_alloc(g_arena, sizeof(int64_t) * (size_t)(n ? n : 1));
        int64_t maxs = 0, maxa = 1;
        for (int i = 0; i < n; i++) {
            Type *p = t->unio.variants[i].payload;
            if (p && g_subst) p = type_substitute(g_arena, p, g_subst->var_names, g_subst->concrete, g_subst->count);
            L->ftype[i] = p;
            L->fname[i] = t->unio.variants[i].name;
            if (p) {
                int64_t s, a;
                ty_layout(p, &s, &a);
                if (s > maxs) maxs = s;
                if (a > maxa) maxa = a;
            }
        }
        bool any_payload = false;
        for (int i = 0; i < n; i++) if (L->ftype[i]) any_payload = true;
        if (!any_payload) {
            L->size = 4; L->align = 4; L->payload_off = 4;
        } else {
            int64_t al = maxa > 4 ? maxa : 4;
            L->payload_off = align_up(4, maxa);
            L->size = align_up(L->payload_off + maxs, al);
            L->align = al;
        }
        for (int i = 0; i < n; i++) L->off[i] = L->payload_off;
    } else {
        int n = t->struc.field_count;
        L->n = n;
        L->ftype = arena_alloc(g_arena, sizeof(Type*) * (size_t)(n ? n : 1));
        L->fname = arena_alloc(g_arena, sizeof(char*) * (size_t)(n ? n : 1));
        L->off = arena_alloc(g_arena, sizeof(int64_t) * (size_t)(n ? n : 1));
        ProbedLayout *pl = NULL;
        if (t->struc.c_name && !t->struc.is_tuple) {
            HEnt *pe = hmap_get(&g_probed_layouts, k2, klen);
            if (pe) pl = pe->ptr;
        }
        int64_t cur = 0, maxa = 1, maxs = 0;
        for (int i = 0; i < n; i++) {
            Type *ft = t->struc.fields[i].type;
            if (g_subst && type_contains_type_var(ft)) ft = instance_type(ft);
            L->ftype[i] = ft;
            L->fname[i] = t->struc.fields[i].name;
            int64_t s, a;
            ty_layout(ft, &s, &a);
            if (t->struc.is_packed) a = 1;     /* no padding, byte-aligned */
            if (a > maxa) maxa = a;
            if (t->struc.is_c_union) {
                L->off[i] = 0;
                if (s > maxs) maxs = s;
            } else {
                cur = align_up(cur, a);
                L->off[i] = cur;
                cur += s;
            }
        }
        if (t->struc.is_c_union) cur = maxs;
        L->size = align_up(cur, maxa);
        L->align = maxa;
        if (pl) {
            L->size = pl->size;
            L->align = pl->align;
            L->ext = arena_alloc(g_arena, sizeof(ExtField) * (size_t)(n > 0 ? n : 1));
            memset(L->ext, 0, sizeof(ExtField) * (size_t)(n > 0 ? n : 1));
            for (int i = 0; i < n; i++)
                for (int j = 0; j < pl->n; j++) {
                    ProbedField *pf = &pl->f[j];
                    if (strcmp(pf->name, L->fname[i]) != 0) continue;
                    ExtField *x = &L->ext[i];
                    int64_t fsz = ty_size(L->ftype[i]);
                    if (pf->scanned) {
                        int64_t w = pf->bit_width;
                        if (pf->bit_off % 8 == 0 && (w == 8 || w == 16 || w == 32 || w == 64)) {
                            L->off[i] = pf->bit_off / 8;
                            x->csize = w / 8;
                        } else {
                            x->is_bit = true;
                            x->bit_off = pf->bit_off;
                            x->bit_width = w;
                            L->off[i] = pf->bit_off / 8;
                        }
                        x->csigned = pf->csigned;
                    } else {
                        L->off[i] = pf->off;
                        x->csize = pf->csize;
                        x->csigned = false;
                    }
                    x->ssize = L->size;
                    x->special = x->is_bit || (x->csize != fsz && val_kind(L->ftype[i]) == VK_INT);
                    break;
                }
        }
    }
    char *kcopy = arena_strdup(g_arena, k2, (int)klen);
    free(k2);
    hmap_put(&g_layouts, kcopy, klen)->ptr = L;
    return L;
}

static void ty_layout(Type *t, int64_t *size, int64_t *align) {
    t = bits_as_int(conc(t));
    if (!t) { *size = 0; *align = 1; return; }
    switch (t->kind) {
    case TYPE_INT8: case TYPE_UINT8: case TYPE_BOOL: *size = 1; *align = 1; return;
    case TYPE_INT16: case TYPE_UINT16: *size = 2; *align = 2; return;
    case TYPE_INT32: case TYPE_UINT32: case TYPE_FLOAT32: *size = 4; *align = 4; return;
    case TYPE_INT64: case TYPE_UINT64: case TYPE_ISIZE: case TYPE_USIZE:
    case TYPE_FLOAT64: case TYPE_POINTER: case TYPE_ANY_PTR: case TYPE_C_FUNC:
        *size = 8; *align = 8; return;
    case TYPE_VOID: case TYPE_NEVER: case TYPE_UNRESOLVED:
        *size = 0; *align = 1; return;
    case TYPE_ENUM:
        ty_layout(t->enu.repr ? t->enu.repr : type_int32(), size, align);
        return;
    case TYPE_SLICE: case TYPE_FUNC:
        *size = 16; *align = 8; return;
    case TYPE_OPTION: {
        if (is_null_sentinel(t)) { *size = 8; *align = 8; return; }
        int64_t s, a;
        ty_layout(t->option.inner, &s, &a);
        *size = align_up(s + 1, a);
        *align = a;
        return;
    }
    case TYPE_RESULT: {
        Type *in = conc(t->result.inner);
        if (!in || in->kind == TYPE_VOID) { *size = 4; *align = 4; return; }
        int64_t s, a;
        ty_layout(in, &s, &a);
        int64_t al = a > 4 ? a : 4;
        *size = align_up(align_up(s, 4) + 4, al);
        *align = al;
        return;
    }
    case TYPE_STRUCT: case TYPE_UNION: {
        Layout *L = agg_layout(t);
        *size = L->size; *align = L->align;
        return;
    }
    case TYPE_FIXED_ARRAY: {
        int64_t s, a;
        ty_layout(t->fixed_array.elem, &s, &a);
        *size = s * fixarr_size(t);
        *align = a;
        return;
    }
    case TYPE_TYPE_VAR: case TYPE_CONST_INT: case TYPE_CONST_EXPR:
    case TYPE_STUB: case TYPE_ERROR: case TYPE_COUNT:
        break;
    }
    internal_error((SrcLoc){0}, "no layout for type %s", type_name(t));
    *size = 8; *align = 8;
}

/* The offset of a result's code, which follows the payload. */
static int32_t result_err_off(Type *t) {
    Type *in = conc(conc(t)->result.inner);
    return !in || in->kind == TYPE_VOID ? 0 : (int32_t)align_up(ty_size(in), 4);
}

/* A struct or tuple field: its offset and type, and for an extern struct
 * how it sits in the C layout when that needs conversion (*x, else NULL);
 * false if absent. */
static bool field_info_x(Type *st, const char *name, int64_t *off, Type **ft, ExtField **x) {
    st = conc(st);
    if (x) *x = NULL;
    if (!st || (st->kind != TYPE_STRUCT)) return false;
    /* A bit-layout struct's field is a C bit field of its integer, at offset 0. */
    if (st->struc.bits_repr) {
        const StructField *f = facts_bits_field(st, name);
        if (!f) return false;
        *off = 0;
        *ft = f->type;
        if (x) {
            ExtField *b = arena_alloc(g_arena, sizeof(ExtField));
            memset(b, 0, sizeof *b);
            b->special = b->is_bit = true;
            b->bit_off = f->bit_lo;
            b->bit_width = f->bit_hi - f->bit_lo;
            b->csigned = type_is_signed(f->type);
            b->ssize = int_width(st);
            *x = b;
        }
        return true;
    }
    Layout *L = agg_layout(st);
    for (int i = 0; i < L->n; i++) {
        if (L->fname[i] == name || strcmp(L->fname[i], name) == 0) {
            *off = L->off[i];
            *ft = L->ftype[i];
            if (x && L->ext && L->ext[i].special) *x = &L->ext[i];
            return true;
        }
    }
    return false;
}

static bool field_info(Type *st, const char *name, int64_t *off, Type **ft) {
    return field_info_x(st, name, off, ft, NULL);
}

/* ================================================================
 * System V classification
 * ================================================================ */

typedef struct {
    int n;          /* eightbytes in registers (0..2), or -1: in memory */
    char cls[2];    /* 'I' integer, 'S' sse */
} Abi;

static void classify_leaves(Type *t, int64_t off, char cls[2]);

static void mark_leaf(int64_t off, char c, char cls[2]) {
    int i = (int)(off / 8);
    if (i < 0 || i > 1) return;
    if (c == 'I' || cls[i] == 'I') cls[i] = 'I';
    else cls[i] = 'S';
}

static void classify_leaves(Type *t, int64_t off, char cls[2]) {
    t = conc(t);
    switch (val_kind(t)) {
    case VK_VOID: return;
    case VK_INT: mark_leaf(off, 'I', cls); return;
    case VK_FLOAT: mark_leaf(off, 'S', cls); return;
    case VK_AGG: break;
    }
    switch (t->kind) {
    case TYPE_SLICE: case TYPE_FUNC:
        mark_leaf(off, 'I', cls); mark_leaf(off + 8, 'I', cls);
        return;
    case TYPE_OPTION:
        classify_leaves(t->option.inner, off, cls);
        mark_leaf(off + ty_size(t->option.inner), 'I', cls);
        return;
    case TYPE_RESULT:
        if (conc(t->result.inner) && conc(t->result.inner)->kind != TYPE_VOID)
            classify_leaves(t->result.inner, off, cls);
        mark_leaf(off + result_err_off(t), 'I', cls);
        return;
    case TYPE_FIXED_ARRAY: {
        int64_t es = ty_size(t->fixed_array.elem);
        int64_t n = fixarr_size(t);
        for (int64_t i = 0; i < n && i * es < 16; i++)
            classify_leaves(t->fixed_array.elem, off + i * es, cls);
        return;
    }
    case TYPE_STRUCT: case TYPE_UNION: {
        Layout *L = agg_layout(t);
        if (t->kind == TYPE_UNION) mark_leaf(off, 'I', cls);
        for (int i = 0; i < L->n; i++)
            if (L->ftype[i]) classify_leaves(L->ftype[i], off + L->off[i], cls);
        return;
    }
    default:
        mark_leaf(off, 'I', cls);
        return;
    }
}

/* Whether a packed struct holds a field (at any depth) off its natural
 * alignment. The System V ABI passes such a struct in memory. */
static bool has_misaligned_field(Type *t, int64_t base) {
    t = conc(t);
    if (!t || t->kind != TYPE_STRUCT || t->struc.bits_repr) return false;
    Layout *L = agg_layout(t);
    for (int i = 0; i < L->n; i++) {
        int64_t at = base + L->off[i];
        if (at % ty_align(L->ftype[i]) != 0) return true;
        if (has_misaligned_field(L->ftype[i], at)) return true;
    }
    return false;
}

static Abi abi_classify(Type *t) {
    Abi a = { 0, { 0, 0 } };
    switch (val_kind(t)) {
    case VK_VOID: return a;
    case VK_INT: a.n = 1; a.cls[0] = 'I'; return a;
    case VK_FLOAT: a.n = 1; a.cls[0] = 'S'; return a;
    case VK_AGG: break;
    }
    int64_t size = ty_size(t);
    if (size == 0) return a;
    if (size > 16 || has_misaligned_field(t, 0)) { a.n = -1; return a; }
    char cls[2] = { 0, 0 };
    classify_leaves(t, 0, cls);
    a.n = size > 8 ? 2 : 1;
    for (int i = 0; i < a.n; i++) a.cls[i] = cls[i] ? cls[i] : 'I';
    return a;
}

/* ================================================================
 * Function state: frame slots, spills, locals, labels
 * ================================================================ */

static HMap g_locals;               /* codegen name -> frame offset */
static int64_t g_frame;             /* bytes allocated below %rbp */
static int32_t *g_spills;           /* the spill slot of each depth */
static int g_spill_n, g_spill_cap, g_spill_depth;
static int g_ret_label;
static Type *g_fn_ret;              /* the function's return type */
static int32_t g_hidden_ret;        /* slot holding the hidden return pointer, or 0 */
static bool g_fn_is_main;
static const struct FnSpec *g_self; /* the function, */
static int g_self_label;            /* where its body starts over (gen_self_tail), */
static int32_t g_self_sp;           /* and the %rsp it starts with, when it uses alloca */
static bool g_tco_ok;               /* no frame address can escape: tail calls allowed */
static bool g_guards_suppressed;    /* inside `unguarded` */
static bool g_overflow_checked;     /* inside `checked` */

static int32_t slot_alloc(int64_t size, int64_t align) {
    if (align < 1) align = 1;
    if (size < 1) size = 1;
    g_frame = align_up(g_frame + size, align);
    return (int32_t)-g_frame;
}

/* A temporary for an aggregate, padded to whole eightbytes so register
 * transfers may read and write full words. */
static int32_t temp_alloc(Type *t) {
    int64_t s, a;
    ty_layout(t, &s, &a);
    return slot_alloc(align_up(s, 8), a > 8 ? a : 8);
}

static int32_t spill_push(void) {
    if (g_spill_depth == g_spill_n) {
        int32_t s = slot_alloc(8, 8);
        DA_APPEND(g_spills, g_spill_n, g_spill_cap, s);
    }
    return g_spills[g_spill_depth++];
}

static void spill_pop(void) { g_spill_depth--; }

/* Registers. A local whose address is never taken may live in a register
 * instead of a frame slot (see "Register locals"): an integer in a
 * callee-saved register, a float in %xmm8-%xmm15 when no call comes while it
 * is live. g_reg_locals maps its name to the register. An integer register
 * always holds the canonical 64-bit form, so it is read and written whole.
 * The function saves the callee-saved registers it uses in frame slots and
 * restores them before it returns or jumps to a tail callee. */
static HMap g_reg_locals;           /* codegen name -> register, REG_XMM + n for %xmm<n> */
enum { REG_XMM = 16 };

static Opnd reg_home(int64_t v) { return v >= REG_XMM ? X((int)(v - REG_XMM)) : R((Reg)v); }

static const Reg SAVED_REGS[] = { RBX, R12, R13, R14, R15 };
enum { NSAVED = sizeof SAVED_REGS / sizeof SAVED_REGS[0] };
static int g_nsaved;                /* the registers the function uses */
static Reg g_save_reg[NSAVED];
static int32_t g_save_slot[NSAVED];

/* Put back the callee-saved registers the function used. */
static void restore_saved(void) {
    for (int i = 0; i < g_nsaved; i++) movq(fp(g_save_slot[i]), R(g_save_reg[i]));
}

/* Where a local lives: its register, or its frame slot, allocated on first
 * sight. */
static Opnd local_home(const char *name, Type *t) {
    size_t n = strlen(name);
    HEnt *e = hmap_get(&g_reg_locals, name, n);
    if (e) return reg_home(e->val);
    e = hmap_get(&g_locals, name, n);
    if (e) return fp((int32_t)e->val);
    int64_t s, a;
    ty_layout(t, &s, &a);
    int32_t off = val_kind(t) == VK_AGG ? slot_alloc(align_up(s, 8), a > 8 ? a : 8)
                                        : slot_alloc(8, 8);
    hmap_put(&g_locals, name, n)->val = off;
    return fp(off);
}

static bool local_find(const char *name, Opnd *home) {
    size_t n = strlen(name);
    HEnt *e = hmap_get(&g_reg_locals, name, n);
    if (e) { *home = reg_home(e->val); return true; }
    e = hmap_get(&g_locals, name, n);
    if (!e) return false;
    *home = fp((int32_t)e->val);
    return true;
}

static void local_bind(const char *name, int32_t off) {
    hmap_put(&g_locals, name, strlen(name))->val = off;
}

/* ---- Loads, stores, normalization ---- */

/* Re-extend r to canonical form for VK_INT type t. */
static void normalize_reg(Type *t, Reg r) {
    int w = int_width(t);
    bool s = int_signed(t);
    if (conc(t)->kind == TYPE_BOOL) { movzbl(R(r), R(r)); return; }
    switch (w) {
    case 1: (s ? movsbq(R(r), R(r)) : movzbl(R(r), R(r))); break;
    case 2: (s ? movswq(R(r), R(r)) : movzwl(R(r), R(r))); break;
    case 4: (s ? movslq(R(r), R(r)) : movl(R(r), R(r))); break;
    default: break;
    }
}

static void normalize(Type *t) { normalize_reg(t, RAX); }

/* Load the integer of type t at mem (or in a register local) into r,
 * extended to canonical form. */
static void load_int_to(Type *t, Opnd mem, Reg r) {
    int w = int_width(t);
    bool s = int_signed(t);
    if (mem.kind == OPND_REG) {         /* already canonical */
        if (mem.base != (int8_t)r) movq(mem, R(r));
        return;
    }
    switch (w) {
    case 1: (s ? movsbq(mem, R(r)) : movzbl(mem, R(r))); break;
    case 2: (s ? movswq(mem, R(r)) : movzwl(mem, R(r))); break;
    case 4: (s ? movslq(mem, R(r)) : movl(mem, R(r))); break;
    default: movq(mem, R(r)); break;
    }
}

static void load_int(Type *t, Opnd mem) { load_int_to(t, mem, RAX); }

/* A slice's len as stored: i64, or i32/i16 under --len-repr 32/16, at
 * offset 8 of the header. A read widens it to the i64 the language sees.
 * Every stored len is in [0, fc_len_max()] (len_cap checks the ones known
 * only at run time), so a store may write all 8 bytes: the header is 16
 * bytes at every width, the pointer's alignment padding a narrow len. */
static Type *len_type(void) {
    return g_len_repr == 16 ? type_int16() : g_len_repr == 32 ? type_int32() : type_int64();
}

static void load_len_to(Opnd mem, Reg r) { load_int_to(len_type(), mem, r); }

/* Widen the len of the header copy at hdr(%rbp) in place, for code that
 * then uses it as an i64 operand. Scratch: %rcx. */
static void widen_len(int32_t hdr) {
    if (g_len_repr >= 64) return;
    load_len_to(fp(hdr + 8), RCX);
    movq(R(RCX), fp(hdr + 8));
}

static void store_int(Type *t, Opnd mem) {
    if (mem.kind == OPND_REG) movq(R(RAX), mem);
    else x_mov(g_cur, int_width(t), R(RAX), mem);
}

/* Load the value of type t stored at mem into the value registers (an
 * aggregate's address into %rax). */
static void load_val(Type *t, Opnd mem) {
    switch (val_kind(t)) {
    case VK_INT: load_int(t, mem); break;
    case VK_FLOAT:
        if (mem.kind == OPND_XMM) movaps(mem, X(0));
        else (is_f32(t) ? movss(mem, X(0)) : movsd(mem, X(0)));
        break;
    case VK_AGG: leaq(mem, R(RAX)); break;
    case VK_VOID: break;
    }
}

/* Copy `size` bytes from src_off(%src) to dst_off(%dst). Scratch: %r11, and
 * %rsi/%rdi/%rcx for large copies. */
static void copy_mem(Reg dst, int64_t dst_off, Reg src, int64_t src_off, int64_t size) {
    if (size <= 0) return;
    if (size > 128) {
        leaq(M(src, src_off), R(R11));
        leaq(M(dst, dst_off), R(RDI));
        movq(R(R11), R(RSI));
        movq(IMM(size), R(RCX));
        rep_movsb();
        return;
    }
    int64_t i = 0;
    for (; i + 8 <= size; i += 8) {
        movq(M(src, (src_off + i)), R(R11));
        movq(R(R11), M(dst, (dst_off + i)));
    }
    if (i + 4 <= size) {
        movl(M(src, (src_off + i)), R(R11));
        movl(R(R11), M(dst, (dst_off + i)));
        i += 4;
    }
    if (i + 2 <= size) {
        movw(M(src, (src_off + i)), R(R11));
        movw(R(R11), M(dst, (dst_off + i)));
        i += 2;
    }
    if (i < size) {
        movb(M(src, (src_off + i)), R(R11));
        movb(R(R11), M(dst, (dst_off + i)));
    }
}

/* Zero `size` bytes at off(%base). Large fills clobber %rax, %rcx, %rdi. */
static void zero_mem(Reg base, int64_t off, int64_t size) {
    if (size <= 0) return;
    if (size > 128) {
        leaq(M(base, off), R(RDI));
        xorl(R(RAX), R(RAX));
        movq(IMM(size), R(RCX));
        rep_stosb();
        return;
    }
    int64_t i = 0;
    for (; i + 8 <= size; i += 8) movq(IMM(0), M(base, (off + i)));
    if (i + 4 <= size) { movl(IMM(0), M(base, (off + i))); i += 4; }
    if (i + 2 <= size) { movw(IMM(0), M(base, (off + i))); i += 2; }
    if (i < size) movb(IMM(0), M(base, (off + i)));
}

/* Store the current value (registers, or the aggregate at (%rax)) at mem.
 * For an aggregate, mem must not be RIP-relative, nor based on %rax or %r11. */
static void store_at(Type *t, Opnd mem) {
    switch (val_kind(t)) {
    case VK_INT: store_int(t, mem); break;
    case VK_FLOAT:
        if (mem.kind == OPND_XMM) movaps(X(0), mem);
        else (is_f32(t) ? movss(X(0), mem) : movsd(X(0), mem));
        break;
    case VK_AGG: copy_mem((Reg)mem.base, mem.disp, RAX, 0, ty_size(t)); break;
    case VK_VOID: break;
    }
}

/* Store the current value into off(%base). The base must not be %rax for an
 * aggregate, nor %r11. */
static void store_val(Type *t, Reg base, int64_t off) { store_at(t, M(base, off)); }

/* ---- Extern struct fields that need conversion ---- */

static void bit_window(ExtField *x, int64_t *wlo, int *wbytes, int *shift) {
    int64_t lo = x->bit_off / 8;
    int64_t hi = (x->bit_off + x->bit_width - 1) / 8;
    int need = (int)(hi - lo + 1);
    int w = need <= 1 ? 1 : need <= 2 ? 2 : need <= 4 ? 4 : 8;
    if (lo + w > x->ssize && x->ssize >= w) lo = x->ssize - w;
    *wlo = lo;
    *wbytes = w;
    *shift = (int)(x->bit_off - lo * 8);
}

static void load_window_r11(int w, Opnd mem) {
    switch (w) {
    case 1: movzbl(mem, R(R11)); break;
    case 2: movzwl(mem, R(R11)); break;
    case 4: movl(mem, R(R11)); break;
    default: movq(mem, R(R11)); break;
    }
}

/* Load the field at (struct_off, field_off) from `base` into %rax as its FC
 * type. The base must not be %rax, %rcx, %rdi or %r11. */
static void load_ext_field(Type *ft, ExtField *x, Reg base, int64_t struct_off, int64_t field_off) {
    if (!x->is_bit) {
        Opnd mem = M(base, field_off);
        switch (x->csize) {
        case 1: (x->csigned ? movsbq(mem, R(RAX)) : movzbl(mem, R(RAX))); break;
        case 2: (x->csigned ? movswq(mem, R(RAX)) : movzwl(mem, R(RAX))); break;
        case 4: (x->csigned ? movslq(mem, R(RAX)) : movl(mem, R(RAX))); break;
        default: movq(mem, R(RAX)); break;
        }
        normalize(ft);
        return;
    }
    int64_t wlo; int w, shift;
    bit_window(x, &wlo, &w, &shift);
    load_window_r11(w, M(base, struct_off + wlo));
    if (shift) shrq(IMM(shift), R(R11));
    int up = 64 - (int)x->bit_width;
    if (up > 0) {
        shlq(IMM(up), R(R11));
        (x->csigned ? sarq(IMM(up), R(R11)) : shrq(IMM(up), R(R11)));
    }
    movq(R(R11), R(RAX));
    normalize(ft);
}

/* Store %rax (an FC value) into the field. Same register rules. */
static void store_ext_field(ExtField *x, Reg base, int64_t struct_off, int64_t field_off) {
    if (!x->is_bit) {
        x_mov(g_cur, (int)x->csize, R(RAX), M(base, field_off));
        return;
    }
    int64_t wlo; int w, shift;
    bit_window(x, &wlo, &w, &shift);
    Opnd mem = M(base, struct_off + wlo);
    int up = 64 - (int)x->bit_width;
    movq(R(RAX), R(RCX));
    if (up > 0) { shlq(IMM(up), R(RCX)); shrq(IMM(up), R(RCX)); }
    if (shift) shlq(IMM(shift), R(RCX));
    load_window_r11(w, mem);
    uint64_t m = (x->bit_width >= 64 ? ~0ULL : ((1ULL << x->bit_width) - 1)) << shift;
    movabsq(~m, R(RDI));
    andq(R(RDI), R(R11));
    orq(R(RCX), R(R11));
    switch (w) {
    case 1: movb(R(R11), mem); break;
    case 2: movw(R(R11), mem); break;
    case 4: movl(R(R11), mem); break;
    default: movq(R(R11), mem); break;
    }
}

static bool fits_imm32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

/* Load an immediate into r. */
static void mov_imm_to(int64_t v, Reg r) {
    if (v == 0) xorl(R(r), R(r));
    else if (fits_imm32(v)) movq(IMM(v), R(r));
    else if (v > 0 && v <= (int64_t)UINT32_MAX) movl(IMM(v), R(r));
    else movabsq(v, R(r));
}

/* Load an immediate into %rax. */
static void mov_imm(int64_t v) { mov_imm_to(v, RAX); }

/* r *= n, for an element size or a count: a power of two shifts. */
static void scale_reg(int64_t n, Reg r) {
    int k = 0;
    while (k < 63 && n != (int64_t)1 << k) k++;
    if (k == 0) return;
    if (k < 63) shlq(IMM(k), R(r));
    else imulq3(n, R(r), R(r));
}

static void mov_imm_reg(int64_t v, Opnd reg64) {
    if (v >= INT32_MIN && v <= INT32_MAX) movq(IMM(v), reg64);
    else movabsq(v, reg64);
}

static HMap g_fconsts;      /* 'f' or 'd' and the bits -> label */

/* The label of a float constant in .rodata. */
static int fconst_label(double v, bool f32, uint64_t *bits) {
    char key[9];
    if (f32) {
        float f = (float)v;
        uint32_t b;
        memcpy(&b, &f, 4);
        *bits = b;
    } else {
        memcpy(bits, &v, 8);
    }
    key[0] = f32 ? 'f' : 'd';
    memcpy(key + 1, bits, 8);
    HEnt *e = hmap_get(&g_fconsts, key, 9);
    if (e) return (int)e->val;
    char *k = arena_alloc(g_arena, 9);
    memcpy(k, key, 9);
    int l = new_label();
    d_align(ASM_RODATA, f32 ? 4 : 8);
    d_def(ASM_RODATA, l);
    d_int(ASM_RODATA, *bits, f32 ? 4 : 8);
    hmap_put(&g_fconsts, k, 9)->val = l;
    return l;
}

/* A float constant as an operand: in .rodata. */
static Opnd fconst(double v, bool f32) {
    uint64_t bits;
    return RIPREL(fconst_label(v, f32, &bits), 0);
}

/* Load a float constant into %xmm<n>. */
static void float_const_to(double v, bool f32, int n) {
    uint64_t bits;
    int l = fconst_label(v, f32, &bits);
    if (bits == 0) xorps(X(n), X(n));
    else (f32 ? movss(RIPREL(l, 0), X(n)) : movsd(RIPREL(l, 0), X(n)));
}

static void float_const(double v, bool f32) { float_const_to(v, f32, 0); }

/* ---- Snapshots: hold the current value while other code runs ---- */

typedef struct { ValKind k; int32_t slot; } Snap;

static Snap snap_save(Type *t) {
    Snap s = { val_kind(t), 0 };
    switch (s.k) {
    case VK_INT: s.slot = spill_push(); movq(R(RAX), fp(s.slot)); break;
    case VK_FLOAT: s.slot = spill_push(); movq(X(0), fp(s.slot)); break;
    case VK_AGG:
        s.slot = temp_alloc(t);
        copy_mem(RBP, s.slot, RAX, 0, ty_size(t));
        break;
    case VK_VOID: break;
    }
    return s;
}

static void snap_restore(Snap s) {
    switch (s.k) {
    case VK_INT: movq(fp(s.slot), R(RAX)); spill_pop(); break;
    case VK_FLOAT: movq(fp(s.slot), X(0)); spill_pop(); break;
    case VK_AGG: leaq(fp(s.slot), R(RAX)); break;
    case VK_VOID: break;
    }
}

/* ================================================================
 * Read-only data: strings, string headers, function values
 * ================================================================ */

static HMap g_strings;      /* bytes -> label */
static HMap g_strhdrs;      /* bytes -> header label */
static HMap g_fnvals;       /* symbol -> function-value label */

/* The label of a NUL-terminated copy of `n` bytes in .rodata. */
static int str_label(const unsigned char *s, int n) {
    HEnt *e = hmap_get(&g_strings, (const char *)s, (size_t)n);
    if (e) return (int)e->val;
    char *k = arena_alloc(g_arena, (size_t)n + 1);
    memcpy(k, s, (size_t)n);
    k[n] = 0;
    int l = new_label();
    d_def(ASM_RODATA, l);
    d_bytes(ASM_RODATA, k, n + 1);
    hmap_put(&g_strings, k, (size_t)n)->val = l;
    return l;
}

static int cstr_label(const char *s) { return str_label((const unsigned char *)s, (int)strlen(s)); }

/* A str value { ptr, len } for literal bytes, in relocated read-only data. */
static int strhdr_label(const unsigned char *s, int n) {
    HEnt *e = hmap_get(&g_strhdrs, (const char *)s, (size_t)n);
    if (e) return (int)e->val;
    int sl = str_label(s, n);
    char *k = arena_alloc(g_arena, (size_t)n + 1);
    memcpy(k, s, (size_t)n);
    k[n] = 0;
    int l = new_label();
    d_align(ASM_RELRO, 8);
    d_def(ASM_RELRO, l);
    d_addr(ASM_RELRO, sl, 0);
    d_int(ASM_RELRO, (uint64_t)n, 8);
    hmap_put(&g_strhdrs, k, (size_t)n)->val = l;
    return l;
}

/* A function value { code, NULL } for a code symbol. */
static int fnval_label(const char *sym) {
    HEnt *e = hmap_get(&g_fnvals, sym, strlen(sym));
    if (e) return (int)e->val;
    int l = new_label();
    d_align(ASM_RELRO, 8);
    d_def(ASM_RELRO, l);
    d_addr(ASM_RELRO, asm_sym(sym), 0);
    d_zero(ASM_RELRO, 8);
    hmap_put(&g_fnvals, sym, strlen(sym))->val = l;
    return l;
}

/* The declared error codes' names, { ptr, len } each, indexed by code -
 * FC_ERROR_CODE_BASE; the names are NUL-terminated too. */
static int g_errnames_label = 0;

static int errnames_label(void) {
    if (g_errnames_label) return g_errnames_label;
    int n = error_code_count();
    g_errnames_label = new_label();
    int *labels = xcalloc((size_t)(n ? n : 1), sizeof(int));
    for (int i = 0; i < n; i++) labels[i] = cstr_label(error_code_info(i).qualified);
    d_align(ASM_RELRO, 8);
    d_def(ASM_RELRO, g_errnames_label);
    for (int i = 0; i < n; i++) {
        d_addr(ASM_RELRO, labels[i], 0);
        d_int(ASM_RELRO, strlen(error_code_info(i).qualified), 8);
    }
    if (n == 0) d_zero(ASM_RELRO, 8);
    free(labels);
    return g_errnames_label;
}

/* Decode a string literal's source text to bytes (caller frees). */
static unsigned char *decode_lit(const char *s, int slen, int *n) {
    *n = decode_str_lit(s, slen, NULL);
    unsigned char *buf = xmalloc(*n > 0 ? (size_t)*n : 1);
    decode_str_lit(s, slen, buf);
    return buf;
}

/* printf-escape raw text (a `%` doubles). */
static char *fmt_escape(const char *s, int n) {
    char *r = xmalloc((size_t)n * 2 + 1);
    int j = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] == '%') r[j++] = '%';
        r[j++] = s[i];
    }
    r[j] = 0;
    return r;
}

/* The label of a failure message "file:line: <rest>" (rest is a printf
 * format whose own text is already escaped). */
static int msg_label(SrcLoc loc, const char *rest) {
    const char *file = loc.filename ? loc.filename : "<unknown>";
    char *ef = fmt_escape(file, (int)strlen(file));
    char *m = str_sprintf("%s:%d: %s", ef, loc.line, rest);
    int l = cstr_label(m);
    free(ef);
    free(m);
    return l;
}

/* ---- Out-of-line failure paths ----
 * fail_begin opens a cold block (returning its label for the conditional
 * jump); the caller moves the message's arguments into %rdx, %rcx, %r8, %r9;
 * fail_end prints with fprintf(stderr, ...) and aborts. Registers hold their
 * values from the jump site. */
static Code *g_cur_saved;
static int g_cold_skip;     /* under -g: the label past a failure path in line */

#define BACKTRACE_SYM "fc_dump_backtrace"

/* Abort, under --backtraces after printing the FC call stack. */
static void call_abort(void) {
    if (g_backtraces) call_sym(BACKTRACE_SYM);
    call_plt("abort");
}

static int fail_begin(void) {
    int l = new_label();
    g_cur_saved = g_cur;
    if (g_debug) {
        /* In line, jumped over: within the scopes of the code around it. */
        g_cold_skip = new_label();
        jmp(g_cold_skip);
    } else {
        g_cur = &g_cold;
    }
    label(l);
    return l;
}

static void fail_end(int msg) {
    movq(GOTREL(asm_sym("stderr")), R(RDI));
    movq(M(RDI, 0), R(RDI));
    leaq(RIPREL(msg, 0), R(RSI));
    xorl(R(RAX), R(RAX));
    call_plt("fprintf");
    call_abort();
    g_cur = g_cur_saved;
    if (g_debug) label(g_cold_skip);
}

/* A failure path with no arguments; returns the label to jump to. */
static int fail_simple(SrcLoc loc, const char *rest) {
    int m = msg_label(loc, rest);
    int l = fail_begin();
    fail_end(m);
    return l;
}

/* Under a narrow --len-repr, a slice length known only at run time (in
 * %rax) must fit the stored width. A slice that long cannot exist, so this
 * fails where it would be built, as the emitted C's fc_len_cap does. */
static void len_cap(SrcLoc loc) {
    if (g_len_repr >= 64) return;
    int m = msg_label(loc, "slice length %llu exceeds length capacity %lld\n");
    int l = fail_begin();
    movq(R(RAX), R(RDX));
    movq(IMM(fc_len_max()), R(RCX));
    fail_end(m);
    movq(IMM(fc_len_max()), R(RCX));
    cmpq(R(RCX), R(RAX));
    jcc(CC_A, l);
}

/* Fail when the length or count in %rax is negative, as the emitted C's
 * fc_neg_len does. */
static void len_nonneg(SrcLoc loc) {
    int m = msg_label(loc, "length is negative: len=%lld\n");
    int l = fail_begin();
    movq(R(RAX), R(RDX));
    fail_end(m);
    testq(R(RAX), R(RAX));
    jcc(CC_S, l);
}

/* ---- Source lines ---- */

static HMap g_files;
static int g_file_count;
static int g_loc_file, g_loc_line;

/* The line table's id of a source file. */
static int file_id(const char *filename) {
    size_t n = strlen(filename);
    HEnt *e = hmap_get(&g_files, filename, n);
    if (e) return (int)e->val;
    int id = ++g_file_count;
    hmap_put(&g_files, filename, n)->val = id;
    asm_file(id, filename);
    return id;
}

static void emit_loc(SrcLoc loc) {
    if (!loc.filename || loc.line <= 0) return;
    int id = file_id(loc.filename);
    if (id == g_loc_file && loc.line == g_loc_line) return;
    g_loc_file = id;
    g_loc_line = loc.line;
    x_loc(g_cur, id, loc.line);
}

/* ---- Debug information (-g) ----
 * The DWARF a debugger reads variables through (x86asm.h). Each binding
 * opens a scope at the code after its value is stored, which ends with the
 * block it was bound in (a body, a match arm, a for loop's body), so scopes
 * nest as the bindings do and a binding hides the one it shadows. Under -g
 * no local lives in a register, and failure paths stay in line: every local
 * is in its frame slot for the whole of its scope, failures included, where
 * a debugger reads and sets it. Types are described as the backend lays
 * them out, named as FC spells them; gdb_printers.py, which the object
 * carries, shows str, slices, options, results, unions and enums as FC
 * writes them. */
static HMap g_dbg_types;            /* type key -> debug type id */
static int *g_dbg_open;             /* the open scopes, the function's first */
static int g_dbg_nopen, g_dbg_capopen;

static int dbg_type_of(Type *t);

/* A key for a type's layout and name: aggregates by their C identity, the
 * rest by structure. */
static const char *dbg_key(Type *t) {
    t = conc(t);
    if (!t) return "void";
    const char *c = t->is_const ? "c" : "";
    switch (t->kind) {
    case TYPE_POINTER:
        return arena_sprintf(g_arena, "%s%s*%s", c, dbg_key(t->pointer.pointee),
                             is_cstr_type(t) ? "s" : "");
    case TYPE_SLICE:
        if (is_str_type(t)) return t->is_const ? "cstr[]" : "str[]";
        return arena_sprintf(g_arena, "%s%s[]", c, dbg_key(t->slice.elem));
    case TYPE_FIXED_ARRAY:
        return arena_sprintf(g_arena, "%s[%lld]", dbg_key(t->fixed_array.elem),
                             (long long)fixarr_size(t));
    case TYPE_OPTION: return arena_sprintf(g_arena, "%s?", dbg_key(t->option.inner));
    case TYPE_RESULT: return arena_sprintf(g_arena, "%s!", dbg_key(t->result.inner));
    case TYPE_FUNC: return arena_sprintf(g_arena, "fn:%s", type_name(t));
    case TYPE_STRUCT: case TYPE_UNION:
        return arena_sprintf(g_arena, "%c:%s", t->kind == TYPE_UNION ? 'U' :
                             t->struc.is_c_union ? 'C' : 'S', agg_key(t));
    case TYPE_ENUM: return arena_sprintf(g_arena, "E:%s", t->enu.name);
    default: return arena_sprintf(g_arena, "%s%s", c, type_name(t));
    }
}

static void dbg_memo(const char *key, int id) {
    if (!hmap_get(&g_dbg_types, key, strlen(key)))
        hmap_put(&g_dbg_types, key, strlen(key))->val = id;
}

/* The integer type of a width and signedness. */
static int dbg_int(int w, bool sign) {
    Type *t = w == 1 ? (sign ? type_int8() : type_uint8())
            : w == 2 ? (sign ? type_int16() : type_uint16())
            : w == 4 ? (sign ? type_int32() : type_uint32())
            : (sign ? type_int64() : type_uint64());
    return dbg_type_of(t);
}

/* A type's name in the debug information: FC's spelling, without a leading
 * const, which a debugger does not need and gdb would respell. */
static const char *dbg_name(Type *t) {
    const char *n = type_name(t);
    return strncmp(n, "const ", 6) == 0 ? n + 6 : n;
}

/* A struct (or C union) named as FC spells its type, behind a typedef of the
 * same name, so a debugger shows the type as `point` and not `struct point`
 * (and still has the name where it drops the typedef, as gdb does for the
 * value a function returns). The typedef is the type's, for members to refer
 * to the struct through it before they are added; returns the struct. */
static int dbg_named(Type *t, const char *key, int64_t size, bool is_union) {
    int st = dbg_struct(dbg_name(t), size, is_union);
    dbg_memo(key, dbg_typedef(dbg_name(t), st));
    return st;
}

static int dbg_make(Type *t, const char *key) {
    switch (t->kind) {
    case TYPE_INT8: case TYPE_INT16: case TYPE_INT32: case TYPE_INT64: case TYPE_ISIZE:
    case TYPE_UINT8: case TYPE_UINT16: case TYPE_UINT32: case TYPE_UINT64: case TYPE_USIZE:
        return dbg_base(dbg_name(t), int_width(t),
                        int_signed(t) ? DBG_ATE_SIGNED : DBG_ATE_UNSIGNED);
    case TYPE_BOOL: return dbg_base("bool", 1, DBG_ATE_BOOLEAN);
    case TYPE_FLOAT32: case TYPE_FLOAT64: return dbg_base(dbg_name(t), ty_size(t), DBG_ATE_FLOAT);
    case TYPE_ANY_PTR: return dbg_pointer(0);
    case TYPE_C_FUNC:
        /* An address, which a debugger shows with the function it is in. */
        return dbg_typedef(dbg_name(t), dbg_pointer(0));
    case TYPE_POINTER:
        if (is_cstr_type(t)) {
            /* Bytes a debugger shows as text, up to the NUL. */
            int ch = dbg_base("u8", 1, DBG_ATE_UNSIGNED_CHAR);
            return dbg_typedef(dbg_name(t), dbg_pointer(ch));
        }
        return dbg_pointer(dbg_type_of(t->pointer.pointee));
    case TYPE_SLICE: {
        int st = dbg_named(t, key, 16, false);
        int elem = is_str_type(t) ? dbg_type_of(type_uint8()) : dbg_type_of(t->slice.elem);
        dbg_member(st, "ptr", dbg_pointer(elem), 0, 0);
        dbg_member(st, "len", dbg_int(g_len_repr / 8, true), 8, 0);
        return st;
    }
    case TYPE_FIXED_ARRAY: {
        int elem = dbg_type_of(t->fixed_array.elem);
        return elem ? dbg_array(elem, fixarr_size(t)) : 0;
    }
    case TYPE_OPTION: {
        if (is_null_sentinel(t)) {
            int in = dbg_type_of(t->option.inner);
            return in ? dbg_typedef(dbg_name(t), in) : 0;
        }
        int st = dbg_named(t, key, ty_size(t), false);
        int in = dbg_type_of(t->option.inner);
        if (in) dbg_member(st, "value", in, 0, 0);
        dbg_member(st, "is_some", dbg_type_of(type_bool()), ty_size(t->option.inner), 0);
        return st;
    }
    case TYPE_RESULT: {
        int st = dbg_named(t, key, ty_size(t), false);
        int in = dbg_type_of(t->result.inner);
        if (in) dbg_member(st, "value", in, 0, 0);
        dbg_member(st, "err", dbg_type_of(type_int32()), result_err_off(t), 0);
        return st;
    }
    case TYPE_FUNC: {
        int st = dbg_named(t, key, 16, false);
        int vp = dbg_type_of(type_any_ptr());
        dbg_member(st, "fn", vp, 0, 0);
        dbg_member(st, "ctx", vp, 8, 0);
        return st;
    }
    case TYPE_STRUCT: {
        if (t->struc.bits_repr) {
            int st = dbg_named(t, key, int_width(t), false);
            for (int i = 0; i < t->struc.field_count; i++) {
                const StructField *f = &t->struc.fields[i];
                int ft = dbg_type_of(f->type);
                if (ft) dbg_member(st, f->name, ft, f->bit_lo, f->bit_hi - f->bit_lo);
            }
            return st;
        }
        Layout *L = agg_layout(t);
        int st = dbg_named(t, key, L->size, t->struc.is_c_union);
        for (int i = 0; i < L->n; i++) {
            ExtField *x = L->ext && L->ext[i].special ? &L->ext[i] : NULL;
            if (x && x->is_bit) {
                int ft = dbg_type_of(L->ftype[i]);
                if (ft) dbg_member(st, L->fname[i], ft, x->bit_off, (int)x->bit_width);
            } else if (x) {
                dbg_member(st, L->fname[i], dbg_int((int)x->csize, x->csigned), L->off[i], 0);
            } else {
                int ft = dbg_type_of(L->ftype[i]);
                if (ft) dbg_member(st, L->fname[i], ft, L->off[i], 0);
            }
        }
        return st;
    }
    case TYPE_UNION: {
        /* { tag, payload }: the tag an anonymous enumeration of the
         * variants (an FC enum always has a name), the payload a C union of
         * theirs. */
        Layout *L = agg_layout(t);
        int st = dbg_named(t, key, L->size, false);
        int tag = dbg_enum(NULL, 4, dbg_type_of(type_int32()));
        for (int i = 0; i < L->n; i++) dbg_enumerator(tag, L->fname[i], i);
        dbg_member(st, "tag", tag, 0, 0);
        int un = 0;
        for (int i = 0; i < L->n; i++) {
            int pt = L->ftype[i] ? dbg_type_of(L->ftype[i]) : 0;
            if (!pt) continue;
            if (!un) un = dbg_struct(NULL, L->size - L->payload_off, true);
            dbg_member(un, L->fname[i], pt, 0, 0);
        }
        if (un) dbg_member(st, "payload", un, L->payload_off, 0);
        return st;
    }
    case TYPE_ENUM: {
        int w = int_width(t);
        bool sign = int_signed(t);
        int en = dbg_enum(dbg_name(t), w, dbg_int(w, sign));
        for (int i = 0; i < t->enu.variant_count; i++) {
            uint64_t v = t->enu.variants[i].value_bits;
            if (sign && w < 8 && (v >> (8 * w - 1)) & 1) v |= ~0ull << (8 * w);
            dbg_enumerator(en, t->enu.variants[i].name, (int64_t)v);
        }
        return dbg_typedef(dbg_name(t), en);
    }
    default:
        return 0;
    }
}

/* The debug type of a type, 0 for one with no value. */
static int dbg_type_of(Type *t) {
    t = conc(t);
    if (type_valueless(t)) return 0;
    const char *key = dbg_key(t);
    HEnt *e = hmap_get(&g_dbg_types, key, strlen(key));
    if (e) return (int)e->val;
    int id = dbg_make(t, key);
    dbg_memo(key, id);      /* unless dbg_named has: then the typedef */
    return (int)hmap_get(&g_dbg_types, key, strlen(key))->val;
}

/* A label here, not one control reaches by: it leaves g_unreached alone. */
static int dbg_here(void) {
    int l = new_label();
    x_label(g_cur, l);
    return l;
}

/* The binding `name` (codegen name `cg`) of type t, just stored: a scope
 * from here holding it. */
static void dbg_bind(const char *name, const char *cg, Type *t, SrcLoc loc) {
    if (!g_debug || !g_dbg_nopen || !name || strcmp(name, "_") == 0) return;
    Opnd home;
    if (!local_find(cg, &home) || home.kind != OPND_MEM) return;
    int ty = dbg_type_of(t);
    if (!ty) return;
    int s = dbg_scope(g_dbg_open[g_dbg_nopen - 1], dbg_here());
    DA_APPEND(g_dbg_open, g_dbg_nopen, g_dbg_capopen, s);
    dbg_variable(s, name, ty, (int32_t)home.disp, loc.filename ? file_id(loc.filename) : 0,
                 loc.line, false);
}

/* A parameter or capture: in the function's own scope. */
static void dbg_param(const char *name, const char *cg, Type *t, SrcLoc loc) {
    if (!g_debug || !g_dbg_nopen || !name || strcmp(name, "_") == 0) return;
    Opnd home;
    if (!local_find(cg, &home) || home.kind != OPND_MEM) return;
    int ty = dbg_type_of(t);
    if (ty) dbg_variable(g_dbg_open[0], name, ty, (int32_t)home.disp,
                         loc.filename ? file_id(loc.filename) : 0, loc.line, true);
}

/* The open scopes, to close those opened after with dbg_close. */
static int dbg_mark(void) { return g_dbg_nopen; }

static void dbg_close(int mark) {
    if (!g_debug || g_dbg_nopen <= mark) return;
    int l = dbg_here();
    while (g_dbg_nopen > mark) dbg_scope_end(g_dbg_open[--g_dbg_nopen], l);
}

/* ---- Defer scopes and loops ---- */

typedef struct DeferScope {
    Expr **defers;
    int count, cap;
    bool is_loop;
    int label;              /* LoopCtx.label */
    struct DeferScope *parent;
} DeferScope;
static DeferScope *g_defer = NULL;

static void defer_push(bool is_loop) {
    DeferScope *ds = xcalloc(1, sizeof *ds);
    ds->is_loop = is_loop;
    ds->parent = g_defer;
    g_defer = ds;
}

static void defer_pop(void) {
    DeferScope *ds = g_defer;
    g_defer = ds->parent;
    free(ds->defers);
    free(ds);
}

static bool has_pending_defers(void) {
    for (DeferScope *ds = g_defer; ds; ds = ds->parent)
        if (ds->count > 0) return true;
    return false;
}

typedef struct LoopCtx {
    int label;              /* of a block run once, which only breaks with it leave */
    int brk, cont;
    int32_t res;            /* the loop's value slot, or 0 */
    Type *res_type;
    struct LoopCtx *parent;
} LoopCtx;
static LoopCtx *g_loop = NULL;

/* The loop that a break or continue with `label` (0: with none) is about. */
static LoopCtx *loop_of(int label) {
    LoopCtx *l = g_loop;
    while (l && l->label != label) l = l->parent;
    return l;
}

/* ================================================================
 * Expressions
 * ================================================================ */

static void gen_expr(Expr *e);
static void gen_addr(Expr *e);
static bool gen_stmts(Expr **stmts, int count, int tail);
static void gen_return(Expr *v);
static const char *eq_helper(Type *t);
static const char *cmp_helper(Type *t);
static void gen_hash(Expr *e);
static void gen_scoped_branch(Expr *branch, int tail);
static bool gen_call(Expr *e, bool want_tail);
static void gen_pat_test(Pattern *pat, int32_t off, Type *t, int fail);
static void gen_pat_bind(Pattern *pat, int32_t off, Type *t);
static const char *cwrap_sym(const Decl *ext);
static const char *ctramp_sym(const char *fn_sym, Type *ft);
static bool extern_const_value(const char *cname, Type *t, int64_t *iv, double *fv);
static bool extern_via_shim(const Decl *d);
static const char *shim_ref(const char *cname);
static int xp_sym(const char *cname);
static void gen_interp(Expr *e, Type *alloc_opt, int32_t al);

enum { TAIL_VALUE, TAIL_DISCARD, TAIL_RETURN };

static void emit_scope_defers(DeferScope *ds) {
    for (int i = ds->count - 1; i >= 0; i--) gen_expr(ds->defers[i]);
}

static void emit_defers_to_loop(void) {
    for (DeferScope *ds = g_defer; ds; ds = ds->parent) {
        emit_scope_defers(ds);
        if (ds->is_loop) break;
    }
}

static void emit_defers_to_label(int label) {
    for (DeferScope *ds = g_defer; ds; ds = ds->parent) {
        emit_scope_defers(ds);
        if (label ? ds->label == label : ds->is_loop) break;
    }
}

static void emit_defers_to_func(void) {
    for (DeferScope *ds = g_defer; ds; ds = ds->parent) emit_scope_defers(ds);
}

static bool defers_to_label_pending(int label) {
    for (DeferScope *ds = g_defer; ds; ds = ds->parent) {
        if (ds->count > 0) return true;
        if (label ? ds->label == label : ds->is_loop) break;
    }
    return false;
}

static bool defers_to_loop_pending(void) { return defers_to_label_pending(0); }

/* The canonical 64-bit pattern of an integer constant of type t. */
static int64_t canon_const(uint64_t v, Type *t) {
    t = conc(t);
    if (t->kind == TYPE_BOOL) return v ? 1 : 0;
    int w = int_width(t) * 8;
    return (int64_t)const_mask_extend(v, w, int_signed(t));
}

/* An enum variant's canonical value. */
static int64_t enum_variant_value(Type *et, const char *vname) {
    et = conc(et);
    for (int i = 0; i < et->enu.variant_count; i++)
        if (et->enu.variants[i].name == vname)
            return canon_const(et->enu.variants[i].value_bits, et);
    return 0;
}

/* ---- Constants for type properties ---- */

static bool type_prop_value(Type *t, const char *prop, int64_t *iv, double *fv, bool *is_float) {
    *is_float = false;
    if (strcmp(prop, "bits") == 0) {
        switch (t->kind) {
        case TYPE_INT8: case TYPE_UINT8: *iv = 8; return true;
        case TYPE_INT16: case TYPE_UINT16: *iv = 16; return true;
        case TYPE_INT32: case TYPE_UINT32: case TYPE_FLOAT32: *iv = 32; return true;
        default: *iv = 64; return true;
        }
    }
    if (type_is_integer(t)) {
        bool mn = strcmp(prop, "min") == 0, mx = strcmp(prop, "max") == 0;
        if (!mn && !mx) return false;
        switch (t->kind) {
        case TYPE_INT8:  *iv = mn ? INT8_MIN : INT8_MAX; return true;
        case TYPE_INT16: *iv = mn ? INT16_MIN : INT16_MAX; return true;
        case TYPE_INT32: *iv = mn ? INT32_MIN : INT32_MAX; return true;
        case TYPE_INT64: case TYPE_ISIZE: *iv = mn ? INT64_MIN : INT64_MAX; return true;
        case TYPE_UINT8:  *iv = mn ? 0 : UINT8_MAX; return true;
        case TYPE_UINT16: *iv = mn ? 0 : UINT16_MAX; return true;
        case TYPE_UINT32: *iv = mn ? 0 : (int64_t)UINT32_MAX; return true;
        case TYPE_UINT64: case TYPE_USIZE: *iv = mn ? 0 : -1; return true;
        default: return false;
        }
    }
    if (type_is_float(t)) {
        bool f = t->kind == TYPE_FLOAT32;
        *is_float = true;
        if (strcmp(prop, "min") == 0) { *fv = f ? 1.17549435082228750797e-38 : 2.2250738585072014e-308; return true; }
        if (strcmp(prop, "max") == 0) { *fv = f ? 3.40282346638528859812e+38 : 1.7976931348623157e+308; return true; }
        if (strcmp(prop, "epsilon") == 0) { *fv = f ? 1.1920928955078125e-07 : 2.220446049250313e-16; return true; }
        if (strcmp(prop, "nan") == 0) { *fv = NAN; return true; }
        if (strcmp(prop, "inf") == 0) { *fv = INFINITY; return true; }
        if (strcmp(prop, "neg_inf") == 0) { *fv = -INFINITY; return true; }
    }
    return false;
}

static void gen_const_of(Type *t, int64_t iv, double fv, bool is_float) {
    if (val_kind(t) == VK_FLOAT) float_const(is_float ? fv : (double)iv, is_f32(t));
    else mov_imm(canon_const((uint64_t)iv, t));
}

/* ---- Leaves: operands that take no code to evaluate ----
 * A binary operator evaluates its left operand, then its right. When the
 * right one is a constant or a read of storage at a fixed place, it can be
 * read after the left operand's code has run, in that order, without a spill
 * to keep the left value meanwhile, and often by the instruction itself. */

static bool const_num(Expr *e, bool *isf, int64_t *iv, double *fv);

/* normalize(t) applied to v. */
static int64_t normalized(int64_t v, Type *t) {
    if (conc(t)->kind == TYPE_BOOL) return v & 0xff;
    bool s = int_signed(t);
    switch (int_width(t)) {
    case 1: return s ? (int64_t)(int8_t)v : (int64_t)(uint8_t)v;
    case 2: return s ? (int64_t)(int16_t)v : (int64_t)(uint16_t)v;
    case 4: return s ? (int64_t)(int32_t)v : (int64_t)(uint32_t)v;
    default: return v;
    }
}

/* An integer constant that takes no code but its load (a literal, a size_of,
 * an enum variant, a type property, a C constant, a const type parameter,
 * or an unchecked integer conversion of one, such as the widening a literal
 * gets from its context): the value gen_expr loads into %rax. Arithmetic on
 * constants is left to the run time, which checks it. */
static bool int_leaf(Expr *e, int64_t *v) {
    switch (e->kind) {
    case EXPR_GUARD: {      /* it governs a conversion inside */
        bool sg = g_guards_suppressed, so = g_overflow_checked;
        if (e->guard.is_overflow_axis) g_overflow_checked = e->guard.enable;
        else g_guards_suppressed = !e->guard.enable;
        bool ok = int_leaf(e->guard.body, v);
        g_guards_suppressed = sg;
        g_overflow_checked = so;
        return ok;
    }
    case EXPR_CAST: {
        Type *from = conc(e->cast.operand->type), *to = conc(e->cast.target);
        if (val_kind(from) != VK_INT || val_kind(to) != VK_INT) return false;
        if (g_overflow_checked && facts_overflow_governs(e, subst_resolve)) return false;
        if (!int_leaf(e->cast.operand, v)) return false;
        *v = normalized(*v, to);
        return true;
    }
    case EXPR_TYPE_VAR_REF: {
        if (!e->type_var_ref.is_const_param) return false;
        Type tv = { 0 };
        tv.kind = TYPE_TYPE_VAR;
        tv.type_var.name = e->type_var_ref.name;
        Type *b = subst_resolve(&tv);
        if (!b || b->kind != TYPE_CONST_INT) return false;
        *v = b->const_int.value;
        return true;
    }
    case EXPR_IDENT:
        if (e->ident.is_std_stream) return false;
        /* fall through */
    case EXPR_INT_LIT: case EXPR_BOOL_LIT: case EXPR_CHAR_LIT:
    case EXPR_SIZE_OF: case EXPR_ALIGN_OF: case EXPR_FIELD: {
        bool isf;
        double fv;
        if (val_kind(e->type) != VK_INT || !const_num(e, &isf, v, &fv) || isf) return false;
        if (e->kind == EXPR_FIELD) *v = canon_const((uint64_t)*v, e->type);
        return true;
    }
    default:
        return false;
    }
}

/* Whether every value of integer type from is one of type to, so both have
 * the same canonical form and the conversion is free (and cannot fail). */
static bool int_widens(Type *from, Type *to) {
    if (conc(to)->kind == TYPE_BOOL) return conc(from)->kind == TYPE_BOOL;
    int wf = int_width(from), wt = int_width(to);
    if (int_signed(from)) return int_signed(to) && wt >= wf;
    return wt > wf || (wt == wf && !int_signed(to));
}

/* Storage at a fixed place: a local or a global, a field or tuple element of
 * one, or the ptr or len of a slice there, or a widening of an integer
 * there; or the same through a pointer in a register local. *m addresses it
 * (or is the register of a register local) and *t is the type gen_expr loads
 * from it, so reading it is that one load. */
static bool fixed_place(Expr *e, Opnd *m, Type **t) {
    while (e->kind == EXPR_GUARD) e = e->guard.body;
    switch (e->kind) {
    case EXPR_CAST: {
        Type *from = conc(e->cast.operand->type), *to = conc(e->cast.target);
        return val_kind(from) == VK_INT && val_kind(to) == VK_INT && int_widens(from, to) &&
               fixed_place(e->cast.operand, m, t);
    }
    case EXPR_IDENT: {
        if (e->ident.is_std_stream || fn_static_target(e)) return false;
        const char *name = e->ident.codegen_name ? e->ident.codegen_name : e->ident.name;
        if (e->ident.is_local) {
            if (!local_find(name, m)) return false;
        } else {
            Symbol *s = e->ident.resolved_sym;
            if (s && s->decl && s->decl->kind == DECL_EXTERN) return false;
            *m = RIPREL(asm_sym(name), 0);
        }
        *t = e->type;
        return true;
    }
    case EXPR_FIELD: {
        if (e->field.is_type_property || e->field.is_variant_constructor || e->field.fixed_array_type)
            return false;
        if (e->field.codegen_name) {
            if (fn_static_target(e) || e->field.is_extern_const) return false;
            *m = RIPREL(asm_sym(e->field.codegen_name), 0);
            *t = e->type;
            return true;
        }
        Type *ot = conc(e->field.object->type), *objt;
        if (!fixed_place(e->field.object, m, &objt) || m->kind != OPND_MEM) return false;
        if (ot->kind == TYPE_SLICE) {
            if (val_kind(e->type) != VK_INT || int_width(e->type) != 8) return false;
            bool len = strcmp(e->field.name, "len") == 0;
            if (len) m->disp += 8;
            *t = len ? len_type() : e->type;
            return true;
        }
        int64_t off;
        ExtField *x;
        if (!field_info_x(ot, e->field.name, &off, t, &x) || x) return false;
        m->disp += off;
        return true;
    }
    case EXPR_DEREF_FIELD: {        /* through a pointer in a register local */
        if (e->field.fixed_array_type) return false;
        Type *objt, *st = conc(conc(e->field.object->type)->pointer.pointee);
        if (!fixed_place(e->field.object, m, &objt) || m->kind != OPND_REG) return false;
        Reg base = (Reg)m->base;
        if (st->kind == TYPE_SLICE) {
            if (val_kind(e->type) != VK_INT || int_width(e->type) != 8) return false;
            bool len = strcmp(e->field.name, "len") == 0;
            *m = M(base, len ? 8 : 0);
            *t = len ? len_type() : e->type;
            return true;
        }
        int64_t off;
        ExtField *x;
        if (!field_info_x(st, e->field.name, &off, t, &x) || x) return false;
        *m = M(base, off);
        return true;
    }
    case EXPR_INDEX: {
        Type *ot = conc(e->index.object->type), *objt, *ft;
        if (ot->kind != TYPE_STRUCT || !ot->struc.is_tuple) return false;
        char nm[24];
        snprintf(nm, sizeof nm, "e%llu", (unsigned long long)e->index.index->int_lit.value);
        int64_t off;
        if (!field_info(ot, intern_cstr(g_intern, nm), &off, &ft)) return false;
        if (!fixed_place(e->index.object, m, &objt) || m->kind != OPND_MEM) return false;
        m->disp += off;
        *t = e->type;
        return true;
    }
    default:
        return false;
    }
}

/* Whether e is an integer leaf: a constant, or a fixed place. */
static bool is_int_leaf(Expr *e) {
    int64_t v;
    Opnd m;
    Type *t;
    return int_leaf(e, &v) || (fixed_place(e, &m, &t) && val_kind(t) == VK_INT);
}

/* Load an integer leaf into r; false, with nothing emitted, if e is not
 * one. */
static bool leaf_to(Expr *e, Reg r) {
    int64_t v;
    Opnd m;
    Type *t;
    if (int_leaf(e, &v)) { mov_imm_to(v, r); return true; }
    if (fixed_place(e, &m, &t) && val_kind(t) == VK_INT) { load_int_to(t, m, r); return true; }
    return false;
}

/* An integer leaf as an instruction's source operand: an immediate that
 * sign-extends from 32 bits, an 8-byte fixed place, or a register local. */
static bool leaf_src(Expr *e, Opnd *o) {
    int64_t v;
    Type *t;
    if (int_leaf(e, &v)) {
        if (!fits_imm32(v)) return false;
        *o = IMM(v);
        return true;
    }
    return fixed_place(e, o, &t) && val_kind(t) == VK_INT &&
           (int_width(t) == 8 || o->kind == OPND_REG);
}

/* A float constant: a literal, or an integer constant (int_leaf) converted
 * to float exactly, so its value is the one the conversion would compute at
 * run time. *v is the value in the expression's own type. */
static bool float_const_val(Expr *e, double *v) {
    if (val_kind(e->type) != VK_FLOAT) return false;
    switch (e->kind) {
    case EXPR_GUARD: {      /* it governs a conversion inside, as in int_leaf */
        bool sg = g_guards_suppressed, so = g_overflow_checked;
        if (e->guard.is_overflow_axis) g_overflow_checked = e->guard.enable;
        else g_guards_suppressed = !e->guard.enable;
        bool ok = float_const_val(e->guard.body, v);
        g_guards_suppressed = sg;
        g_overflow_checked = so;
        return ok;
    }
    case EXPR_FLOAT_LIT:
        *v = e->float_lit.value;
        if (e->float_lit.lit_type->kind == TYPE_FLOAT32) *v = (double)(float)*v;
        return true;
    case EXPR_CAST: {
        Type *from = conc(e->cast.operand->type);
        int64_t n;
        if (val_kind(from) != VK_INT || !int_leaf(e->cast.operand, &n)) return false;
        bool big = !int_signed(from) && int_width(from) == 8 && n < 0;   /* >= 2^63 */
        bool f = is_f32(e->type);
        double x = big ? (f ? (double)(float)(uint64_t)n : (double)(uint64_t)n)
                       : (f ? (double)(float)n : (double)n);
        /* exact: converting back gives n (the range test keeps the cast defined) */
        if (big ? !(x < 18446744073709551616.0) || (uint64_t)x != (uint64_t)n
                : !(x < 9223372036854775808.0) || (int64_t)x != n) return false;
        *v = x;
        return true;
    }
    default:
        return false;
    }
}

/* Load a float leaf (a constant, or a fixed place) into %xmm<n>. Scratch:
 * %r11. */
static bool float_leaf_to(Expr *e, int n) {
    Opnd m;
    Type *t;
    double c;
    if (float_const_val(e, &c)) {
        float_const_to(c, is_f32(e->type), n);
        return true;
    }
    while (e->kind == EXPR_GUARD) e = e->guard.body;
    if (!fixed_place(e, &m, &t) || val_kind(t) != VK_FLOAT) return false;
    if (m.kind == OPND_XMM) { if (m.base != n) movaps(m, X(n)); }
    else (is_f32(t) ? movss(m, X(n)) : movsd(m, X(n)));
    return true;
}

/* Put a source operand into %rcx, where an instruction needs it there. */
static void src_to_rcx(Opnd o) {
    if (o.kind == OPND_IMM) mov_imm_to(o.disp, RCX);
    else if (!(o.kind == OPND_REG && o.base == RCX)) movq(o, R(RCX));
}

/* ---- Holds: a value kept while its sibling is evaluated ----
 * Code that makes no call leaves %r8-%r10 and %xmm2-%xmm4 alone (calls use
 * them for arguments), so a value held across such code stays in one of
 * them, nested holds in the next; else it goes to a spill slot. */

static const Reg HOLD_REGS[] = { R10, R9, R8 };
enum { NHOLD = sizeof HOLD_REGS / sizeof HOLD_REGS[0] };
static int g_hold_n;

/* Whether evaluating e makes no call (but on a failure path, which does not
 * return): a conservative test. Nothing it accepts assigns either, so code
 * it accepts has no effect, and a read may move across it. */
static bool call_free(Expr *e) {
    switch (e->kind) {
    case EXPR_INT_LIT: case EXPR_FLOAT_LIT: case EXPR_BOOL_LIT: case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT: case EXPR_CSTRING_LIT: case EXPR_IDENT: case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF: case EXPR_TYPE_VAR_REF:
        return true;
    case EXPR_GUARD:
        return call_free(e->guard.body);
    case EXPR_CAST: {
        Type *from = conc(e->cast.operand->type), *to = conc(e->cast.target);
        if (is_cstr_type(from) && is_str_type(to)) return false;
        return call_free(e->cast.operand);
    }
    case EXPR_BINARY:
        if (op_calls_eq(e->binary.op, e->binary.left->type) ||
            op_calls_cmp(e->binary.op, e->binary.left->type))
            return false;
        return call_free(e->binary.left) && call_free(e->binary.right);
    case EXPR_UNARY_PREFIX:
        return call_free(e->unary_prefix.operand);
    case EXPR_FIELD: case EXPR_DEREF_FIELD:
        return !e->field.object || call_free(e->field.object);
    case EXPR_INDEX:
        return call_free(e->index.object) && call_free(e->index.index);
    default:
        return false;
    }
}

/* Hold %rax (%xmm0 when is_float) while `sibling` is evaluated; hold_take
 * gives the place to read it back from, and hold_pop ends the hold. */
static Opnd hold_push(Expr *sibling, bool is_float) {
    Opnd h;
    if (g_hold_n < NHOLD && call_free(sibling)) {
        h = is_float ? X(2 + g_hold_n) : R(HOLD_REGS[g_hold_n]);
        g_hold_n++;
    } else {
        h = fp(spill_push());
    }
    if (is_float) (h.kind == OPND_XMM ? movaps(X(0), h) : movq(X(0), h));
    else movq(R(RAX), h);
    return h;
}

static void hold_pop(Opnd h) {
    if (h.kind == OPND_MEM) spill_pop();
    else g_hold_n--;
}

/* ---- Identifiers and globals ---- */

/* The code a static function's FC value holds: the function's own, or an
 * extern's context-taking wrapper. */
static const char *static_fn_value_sym(const Expr *e) {
    bool is_extern;
    const char *sym = static_fn_sym(e, &is_extern);
    if (!is_extern) return sym;
    const Expr *t = fn_static_target(e);
    const Symbol *s = t->kind == EXPR_IDENT ? t->ident.resolved_sym : t->field.resolved_member;
    return cwrap_sym(s->decl);
}

/* A static function used as an FC value: the address of a { code, NULL }
 * constant. */
static void gen_static_fn_value(Expr *e) {
    leaq(RIPREL(fnval_label(static_fn_value_sym(e)), 0), R(RAX));
}

/* A static function as a C function pointer: an FC function's trampoline
 * (no context argument), or an extern's own symbol. */
static void gen_c_fn_pointer(Expr *e) {
    bool is_extern;
    const char *sym = static_fn_sym(e, &is_extern);
    const Expr *tg = fn_static_target(e);
    const Symbol *ts = !tg ? NULL : tg->kind == EXPR_IDENT ? tg->ident.resolved_sym
                     : tg->kind == EXPR_FIELD ? tg->field.resolved_member : NULL;
    if (is_extern && ts && extern_via_shim(ts->decl)) movq(RIPREL(xp_sym(shim_ref(sym)), 0), R(RAX));
    else if (is_extern) movq(GOTREL(asm_sym(sym)), R(RAX));
    else leaq(RIPREL(asm_sym(ctramp_sym(sym, conc(e->type))), 0), R(RAX));
}

/* A C function pointer constant: a #define may name a function, whose address
 * only the linker knows, so the shim holds the value rather than the probe. */
static bool is_c_fn_const(Type *t) {
    t = conc(t);
    if (t->kind == TYPE_OPTION) t = conc(t->option.inner);
    return t->kind == TYPE_C_FUNC;
}

static void gen_extern_const(const char *cname, Type *t, SrcLoc loc) {
    if (is_c_fn_const(t)) {
        movq(RIPREL(xp_sym(shim_ref(cname)), 0), R(RAX));
        return;
    }
    int64_t iv = 0; double fv = 0;
    if (!extern_const_value(cname, t, &iv, &fv)) {
        internal_error(loc, "no value for extern constant '%s'", cname);
        return;
    }
    if (val_kind(t) == VK_FLOAT) float_const(fv, is_f32(t));
    else if (is_cstr_type(conc(t))) {
        /* A string #define: the probe recorded its bytes. */
        leaq(RIPREL((int)iv, 0), R(RAX));
    } else mov_imm(canon_const((uint64_t)iv, t));
}

static void gen_ident(Expr *e) {
    if (e->ident.is_std_stream) {
        movq(GOTREL(asm_sym(e->ident.name)), R(RAX));
        movq(M(RAX, 0), R(RAX));
        return;
    }
    if ((!e->ident.is_local || e->ident.is_outer_static_fn) && fn_static_target(e)) {
        gen_static_fn_value(e);
        return;
    }
    const char *name = e->ident.codegen_name ? e->ident.codegen_name : e->ident.name;
    if (e->ident.is_local) {
        Opnd home;
        if (!local_find(name, &home)) {
            internal_error(e->loc, "unknown local '%s'", name);
            return;
        }
        load_val(e->type, home);
        return;
    }
    Symbol *s = e->ident.resolved_sym;
    if (s && s->decl && s->decl->kind == DECL_EXTERN) {
        gen_extern_const(s->decl->ext.name, e->type, e->loc);
        return;
    }
    load_val(e->type, RIPREL(asm_sym(name), 0));
}

/* ---- Address of an lvalue ---- */

static Opnd gen_slice_elem(Expr *e, bool sib);
static Opnd gen_ptr_elem(Expr *e, bool sib);

static void gen_addr(Expr *e) {
    switch (e->kind) {
    case EXPR_IDENT: {
        const char *name = e->ident.codegen_name ? e->ident.codegen_name : e->ident.name;
        if (e->ident.is_local) {
            Opnd home;
            if (!local_find(name, &home)) { internal_error(e->loc, "unknown local '%s'", name); return; }
            if (home.kind != OPND_MEM) { internal_error(e->loc, "the address of register local '%s'", name); return; }
            leaq(home, R(RAX));
        } else {
            leaq(RIPREL(asm_sym(name), 0), R(RAX));
        }
        return;
    }
    case EXPR_FIELD: {
        if (e->field.codegen_name) { leaq(RIPREL(asm_sym(e->field.codegen_name), 0), R(RAX)); return; }
        int64_t off; Type *ft; ExtField *x;
        gen_expr(e->field.object);
        if (field_info_x(e->field.object->type, e->field.name, &off, &ft, &x)) {
            if (x) internal_error(e->loc, "the address of C field '%s' (a bit field, or a different width)", e->field.name);
            if (off) leaq(M(RAX, off), R(RAX));
        } else internal_error(e->loc, "no field '%s'", e->field.name);
        return;
    }
    case EXPR_DEREF_FIELD: {
        int64_t off; Type *ft; ExtField *x;
        gen_expr(e->field.object);
        Type *pt = conc(e->field.object->type);
        if (field_info_x(pt->pointer.pointee, e->field.name, &off, &ft, &x)) {
            if (x) internal_error(e->loc, "the address of C field '%s' (a bit field, or a different width)", e->field.name);
            if (off) leaq(M(RAX, off), R(RAX));
        } else internal_error(e->loc, "no field '%s'", e->field.name);
        return;
    }
    case EXPR_INDEX: {
        Type *ot = conc(e->index.object->type);
        if (ot->kind == TYPE_STRUCT && ot->struc.is_tuple) {
            gen_expr(e->index.object);
            char nm[24];
            snprintf(nm, sizeof nm, "e%llu", (unsigned long long)e->index.index->int_lit.value);
            int64_t off; Type *ft;
            if (field_info(ot, intern_cstr(g_intern, nm), &off, &ft) && off)
                leaq(M(RAX, off), R(RAX));
            return;
        }
        if (ot->kind == TYPE_SLICE) gen_slice_elem(e, false);
        else gen_ptr_elem(e, false);
        return;
    }
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op == TOK_STAR) { gen_expr(e->unary_prefix.operand); return; }
        break;
    case EXPR_GUARD: {
        bool sg = g_guards_suppressed, so = g_overflow_checked;
        if (e->guard.is_overflow_axis) g_overflow_checked = e->guard.enable;
        else g_guards_suppressed = !e->guard.enable;
        gen_addr(e->guard.body);
        g_guards_suppressed = sg; g_overflow_checked = so;
        return;
    }
    default:
        break;
    }
    /* An rvalue aggregate already lives at an address. */
    gen_expr(e);
    if (val_kind(e->type) != VK_AGG) internal_error(e->loc, "address of a non-lvalue");
}

static bool sib_scale(int64_t es) { return es == 1 || es == 2 || es == 4 || es == 8; }

/* s[i] with the bounds check: the element's place, at (%rax) or, with sib,
 * indexed by %rax from %rcx. */
/* The storage of a struct's fixed-array field f when it needs no code to
 * find: in a local or a global, or through a pointer in a register local. */
static bool fixed_array_place(Expr *f, Opnd *m) {
    Type *t, *st = conc(f->field.object->type);
    if (f->kind == EXPR_DEREF_FIELD) st = conc(st->pointer.pointee);
    int64_t off;
    Type *ft;
    ExtField *x;
    if (!field_info_x(st, f->field.name, &off, &ft, &x) || x) return false;
    if (!fixed_place(f->field.object, m, &t)) return false;
    if (f->kind == EXPR_DEREF_FIELD) {
        if (m->kind != OPND_REG) return false;
        *m = M((Reg)m->base, off);
    } else {
        if (m->kind != OPND_MEM) return false;
        m->disp += off;
    }
    return true;
}

/* A slice field one load away, p.f with the pointer p at a fixed place in
 * memory (a local's frame slot, a global, a field of either): *pm is the
 * pointer's place and *off the field's offset. */
static bool near_slice_field(Expr *obj, Opnd *pm, int64_t *off) {
    Type *t, *ft;
    ExtField *x;
    while (obj->kind == EXPR_GUARD) obj = obj->guard.body;
    if (obj->kind != EXPR_DEREF_FIELD || obj->field.fixed_array_type ||
        conc(obj->type)->kind != TYPE_SLICE)
        return false;
    Type *st = conc(conc(obj->field.object->type)->pointer.pointee);
    if (st->kind != TYPE_STRUCT || !field_info_x(st, obj->field.name, off, &ft, &x) || x)
        return false;
    return fixed_place(obj->field.object, pm, &t) && pm->kind == OPND_MEM;
}

/* For an index that makes no call: when the slice's header is at a fixed
 * place, or one load away (near_slice_field), the index into a register
 * (*ix: %rax, or the register local that holds it) and the header's place
 * (*hdr), the pointer to it loaded into %rdx after the index unless !load
 * (no bounds check will read it). False, with nothing emitted, when the
 * header takes code. */
static bool index_near(Expr *e, Reg *ix, Opnd *hdr, bool load) {
    Opnd m, pm;
    Type *t;
    int64_t off = 0;
    bool fixed = fixed_place(e->index.object, hdr, &t);
    if (!fixed && !near_slice_field(e->index.object, &pm, &off)) return false;
    *ix = RAX;
    if (fixed_place(e->index.index, &m, &t) && m.kind == OPND_REG) *ix = (Reg)m.base;
    else gen_expr(e->index.index);
    if (!fixed) {
        if (load) movq(pm, R(RDX));
        *hdr = M(RDX, off);
    }
    return true;
}

/* The index into a register, returned: %rax, or the register local that
 * holds it. The container's place is in *at: evaluated first when it takes
 * code (eval: its address or value into %rax), else just found. The place
 * is then based on %rdx. */
static Reg index_operands(Expr *e, Opnd *at, bool found, void (*eval)(Expr *)) {
    if (found) {
        Opnd m;
        Type *t;
        if (fixed_place(e->index.index, &m, &t) && m.kind == OPND_REG) return (Reg)m.base;
        gen_expr(e->index.index);
        return RAX;
    }
    eval(e->index.object);
    if (is_int_leaf(e->index.index)) {
        movq(R(RAX), R(RDX));
        leaf_to(e->index.index, RAX);
    } else {
        Opnd h = hold_push(e->index.index, false);
        gen_expr(e->index.index);
        movq(h, R(RDX));
        hold_pop(h);
    }
    *at = M(RDX, 0);
    return RAX;
}

/* The bounds check of the index in ix against len (an operand). */
static void index_check(Expr *e, Reg ix, Opnd len) {
    if (g_guards_suppressed && facts_guard_governs(e, subst_resolve)) return;
    bool uns = !int_signed(e->index.index->type);
    if (len.kind == OPND_IMM && !fits_imm32(len.disp)) {
        movabsq(len.disp, R(RCX));
        len = R(RCX);
    } else if (len.kind == OPND_MEM && g_len_repr < 64) {
        load_len_to(len, RCX);
        len = R(RCX);
    }
    cmpq(len, R(ix));
    int m = msg_label(e->loc, uns ? "slice index out of range: index=%llu len=%llu\n"
                                  : "slice index out of range: index=%lld len=%llu\n");
    int l = fail_begin();
    if (len.kind == OPND_IMM) mov_imm_to(len.disp, RCX);
    else if (!(len.kind == OPND_REG && len.base == RCX)) movq(len, R(RCX));
    movq(R(ix), R(RDX));
    fail_end(m);
    jcc(CC_AE, l);
}

/* The container is evaluated before the index. One found without code is
 * found after it instead, which is the same when the index has no effect
 * (call_free), or when the container is storage at a fixed address. */
static Opnd gen_slice_elem(Expr *e, bool sib) {
    Type *ot = conc(e->index.object->type);
    int64_t es = ty_size(ot->slice.elem);
    Expr *obj = e->index.object;
    bool pure = call_free(e->index.index);
    while (obj->kind == EXPR_GUARD) obj = obj->guard.body;
    if ((obj->kind == EXPR_FIELD || obj->kind == EXPR_DEREF_FIELD) && obj->field.fixed_array_type) {
        /* A fixed-array field: indexed in place, its length a constant. In a
         * local or a global it stays where it is; through a pointer, the
         * index might change the pointer. */
        Opnd arr;
        bool found = fixed_array_place(obj, &arr) && (pure || arr.base == RBP || arr.base == RIP);
        Reg ix = index_operands(e, &arr, found, gen_addr);
        index_check(e, ix, IMM(fixarr_size(obj->field.fixed_array_type)));
        if (arr.base != RIP && arr.index < 0 && sib_scale(es)) {
            Opnd el = MI((Reg)arr.base, ix, (int)es, arr.disp);
            if (sib) return el;
            leaq(el, R(RAX));
            return M(RAX, 0);
        }
        if (ix != RAX) movq(R(ix), R(RAX));
        scale_reg(es, RAX);
        leaq(arr, R(RCX));
        addq(R(RCX), R(RAX));
        return M(RAX, 0);
    }
    Opnd hdr;       /* the slice: its ptr, then its len */
    Reg ix = RAX;
    if (pure && index_near(e, &ix, &hdr, true)) {
        /* found after the index, which cannot change it */
    } else if (pure) {
        ix = index_operands(e, &hdr, false, gen_expr);
    } else {
        /* The index might change the slice where it is: a copy first. */
        gen_expr(e->index.object);
        hdr = fp(temp_alloc(ot));
        copy_mem(RBP, hdr.disp, RAX, 0, 16);
        gen_expr(e->index.index);
    }
    Opnd len = hdr;
    len.disp += 8;
    index_check(e, ix, len);
    if (sib && sib_scale(es)) {
        movq(hdr, R(RCX));
        return MI(RCX, ix, (int)es, 0);
    }
    if (ix != RAX) movq(R(ix), R(RAX));
    scale_reg(es, RAX);
    addq(hdr, R(RAX));
    return M(RAX, 0);
}

/* p[i], unchecked: the element's place, at (%rax) or, with sib, indexed. */
static Opnd gen_ptr_elem(Expr *e, bool sib) {
    int64_t es = ty_size(conc(e->index.object->type)->pointer.pointee);
    gen_expr(e->index.object);
    if (leaf_to(e->index.index, RCX)) {
        if (sib && sib_scale(es)) return MI(RAX, RCX, (int)es, 0);
        scale_reg(es, RCX);
        addq(R(RCX), R(RAX));
        return M(RAX, 0);
    }
    Opnd h = hold_push(e->index.index, false);
    gen_expr(e->index.index);
    scale_reg(es, RAX);
    addq(h, R(RAX));
    hold_pop(h);
    return M(RAX, 0);
}

/* ---- Fields ---- */

static void gen_field(Expr *e) {
    Opnd m;
    Type *mt;
    if (fixed_place(e, &m, &mt)) { load_val(mt, m); return; }
    if (e->field.is_type_property) {
        const char *cg = e->field.codegen_name;
        char *endp;
        long long v = strtoll(cg, &endp, 10);
        if (*cg && *endp == 0) { mov_imm(canon_const((uint64_t)v, e->type)); return; }
        Expr *obj = e->field.object;
        Type *pt = obj->kind == EXPR_IDENT
            ? type_from_name(obj->ident.name, (int)strlen(obj->ident.name)) : NULL;
        int64_t iv; double fv; bool isf;
        if (pt && type_prop_value(pt, e->field.name, &iv, &fv, &isf)) {
            gen_const_of(e->type, iv, fv, isf);
            return;
        }
        internal_error(e->loc, "unknown type property '%s'", e->field.name);
        return;
    }
    if (e->field.codegen_name) {
        if (fn_static_target(e)) { gen_static_fn_value(e); return; }
        if (e->field.is_extern_const) {
            gen_extern_const(e->field.codegen_name, e->type, e->loc);
            return;
        }
        load_val(e->type, RIPREL(asm_sym(e->field.codegen_name), 0));
        return;
    }
    if (e->field.is_variant_constructor) {
        Type *t = conc(e->type);
        if (t->kind == TYPE_ENUM) { mov_imm(enum_variant_value(t, e->field.name)); return; }
        int32_t tmp = temp_alloc(t);
        zero_mem(RBP, tmp, ty_size(t));
        movl(IMM(union_variant_index(t, e->field.name)), fp(tmp));
        leaq(fp(tmp), R(RAX));
        return;
    }
    if (e->field.object->kind == EXPR_TYPE_VAR_REF && g_subst) {
        Type *c = subst_lookup(e->field.object->type_var_ref.name);
        int64_t iv; double fv; bool isf;
        if (c && type_prop_value(conc(c), e->field.name, &iv, &fv, &isf)) {
            gen_const_of(e->type, iv, fv, isf);
            return;
        }
        internal_error(e->loc, "type has no property '%s'", e->field.name);
        return;
    }
    Type *ot = conc(e->field.object->type);
    if (e->field.fixed_array_type) {
        Type *fat = e->field.fixed_array_type;
        gen_addr(e);
        int32_t tmp = slot_alloc(16, 8);
        movq(R(RAX), fp(tmp));
        movq(IMM(fixarr_size(fat)), fp(tmp + 8));
        leaq(fp(tmp), R(RAX));
        return;
    }
    if (ot->kind == TYPE_OPTION) {
        bool some = strcmp(e->field.name, "is_some") == 0;
        gen_expr(e->field.object);
        if (is_null_sentinel(ot)) testq(R(RAX), R(RAX));
        else cmpb(IMM(0), M(RAX, ty_size(ot->option.inner)));
        (some ? setcc(CC_NE, R(RAX)) : setcc(CC_E, R(RAX)));
        movzbl(R(RAX), R(RAX));
        return;
    }
    if (ot->kind == TYPE_RESULT) {
        bool okf = strcmp(e->field.name, "is_ok") == 0;
        gen_expr(e->field.object);
        cmpl(IMM(0), M(RAX, result_err_off(ot)));
        (okf ? setcc(CC_E, R(RAX)) : setcc(CC_NE, R(RAX)));
        movzbl(R(RAX), R(RAX));
        return;
    }
    if (ot->kind == TYPE_SLICE) {
        gen_expr(e->field.object);
        (strcmp(e->field.name, "len") == 0 ? load_len_to(M(RAX, 8), RAX) : movq(M(RAX, 0), R(RAX)));
        return;
    }
    int64_t off; Type *ft; ExtField *x;
    gen_expr(e->field.object);
    if (!field_info_x(ot, e->field.name, &off, &ft, &x)) {
        internal_error(e->loc, "no field '%s' in %s", e->field.name, type_name(ot));
        return;
    }
    if (x && ot->struc.bits_repr) {     /* the integer is in %rax: shift and extend */
        if (x->bit_off) shrq(IMM(x->bit_off), R(RAX));
        int up = 64 - (int)x->bit_width;
        if (up > 0) {
            shlq(IMM(up), R(RAX));
            (x->csigned ? sarq(IMM(up), R(RAX)) : shrq(IMM(up), R(RAX)));
        }
        normalize(ft);
        return;
    }
    if (x) { movq(R(RAX), R(RDX)); load_ext_field(ft, x, RDX, 0, off); return; }
    load_val(ft, M(RAX, off));
}

static void gen_deref_field(Expr *e) {
    Type *pt = conc(e->field.object->type);
    Type *st = conc(pt->pointer.pointee);
    if (e->field.fixed_array_type) {
        gen_addr(e);
        int32_t tmp = slot_alloc(16, 8);
        movq(R(RAX), fp(tmp));
        movq(IMM(fixarr_size(e->field.fixed_array_type)), fp(tmp + 8));
        leaq(fp(tmp), R(RAX));
        return;
    }
    gen_expr(e->field.object);
    if (st->kind == TYPE_SLICE) {
        (strcmp(e->field.name, "len") == 0 ? load_len_to(M(RAX, 8), RAX) : movq(M(RAX, 0), R(RAX)));
        return;
    }
    int64_t off; Type *ft; ExtField *x;
    if (!field_info_x(st, e->field.name, &off, &ft, &x)) {
        internal_error(e->loc, "no field '%s'", e->field.name);
        return;
    }
    if (x) { movq(R(RAX), R(RDX)); load_ext_field(ft, x, RDX, 0, off); return; }
    load_val(ft, M(RAX, off));
}

/* ---- Binary operators ---- */

/* The condition a comparison operator tests, or -1. */
static int cond_for(int op, bool sgn) {
    switch (op) {
    case TOK_EQEQ: return CC_E;
    case TOK_BANGEQ: return CC_NE;
    case TOK_LT: return sgn ? CC_L : CC_B;
    case TOK_LTEQ: return sgn ? CC_LE : CC_BE;
    case TOK_GT: return sgn ? CC_G : CC_A;
    case TOK_GTEQ: return sgn ? CC_GE : CC_AE;
    default: return -1;
    }
}

static void overflow_fail_jump(SrcLoc loc, const char *what, Cond cc) {
    char *rest = str_sprintf("integer overflow in %s\n", what);
    int l = fail_simple(loc, rest);
    free(rest);
    jcc(cc, l);
}

/* Evaluate two operands: left into %rax, right into %rcx (ints), or left into
 * %xmm0 and right into %xmm1 (floats). */
static void gen_operands(Expr *l, Expr *r) {
    if (val_kind(l->type) == VK_FLOAT) {
        gen_expr(l);
        if (float_leaf_to(r, 1)) return;
        Opnd h = hold_push(r, true);
        gen_expr(r);
        movaps(X(0), X(1));
        (h.kind == OPND_XMM ? movaps(h, X(0)) : movq(h, X(0)));
        hold_pop(h);
        return;
    }
    int64_t v;
    if (int_leaf(l, &v)) {      /* a constant: nothing can change it meanwhile */
        gen_expr(r);
        movq(R(RAX), R(RCX));
        mov_imm(v);
        return;
    }
    gen_expr(l);
    if (leaf_to(r, RCX)) return;
    Opnd h = hold_push(r, false);
    gen_expr(r);
    movq(R(RAX), R(RCX));
    movq(h, R(RAX));
    hold_pop(h);
}

/* x / c and x % c for a constant c that is neither 0 nor, signed, -1: no
 * check can fail, and a power of two takes shifts instead of a division.
 * The 64-bit arithmetic on the canonical form gives the narrow type's
 * result in canonical form. */
static void gen_divmod_const(int op, bool sgn, Type *rt, uint64_t c) {
    int k = 0;
    while (k < 64 && c != (uint64_t)1 << k) k++;
    bool div = op == TOK_SLASH;
    if (k == 0) {                               /* c == 1 */
        if (!div) xorl(R(RAX), R(RAX));
        return;
    }
    if (k < 64 && !sgn) {
        if (div) shrq(IMM(k), R(RAX));
        else if (k < 32) andq(IMM((int64_t)(c - 1)), R(RAX));
        else { mov_imm_to((int64_t)(c - 1), RCX); andq(R(RCX), R(RAX)); }
        return;
    }
    if (k < 63) {
        /* Signed: rounding toward zero adds c - 1 to a negative x first.
         * %rdx = x < 0 ? c - 1 : 0. */
        movq(R(RAX), R(RDX));
        sarq(IMM(63), R(RDX));
        shrq(IMM(64 - k), R(RDX));
        addq(R(RDX), R(RAX));
        if (div) {
            sarq(IMM(k), R(RAX));
        } else {
            if (k < 32) andq(IMM((int64_t)(c - 1)), R(RAX));
            else { mov_imm_to((int64_t)(c - 1), RCX); andq(R(RCX), R(RAX)); }
            subq(R(RDX), R(RAX));
        }
        return;
    }
    mov_imm_to((int64_t)c, RCX);
    if (sgn) { cqo(); idivq(R(RCX)); }
    else { xorl(R(RDX), R(RDX)); divq(R(RCX)); }
    if (!div) movq(R(RDX), R(RAX));
    normalize(rt);
}

static void gen_divmod(Expr *e, Type *rt) {
    int op = e->binary.op;
    bool sgn = int_signed(rt);
    int64_t c;
    if (int_leaf(e->binary.right, &c) && c != 0 && !(sgn && c == -1)) {
        gen_expr(e->binary.left);
        gen_divmod_const(op, sgn, rt, (uint64_t)c);
        return;
    }
    gen_operands(e->binary.left, e->binary.right);
    bool need_zero = !(g_guards_suppressed && facts_guard_governs(e, subst_resolve));
    if (need_zero) {
        int l = fail_simple(e->loc, op == TOK_SLASH ? "divide by zero\n" : "modulo by zero\n");
        testq(R(RCX), R(RCX));
        jcc(CC_E, l);
    }
    if (!sgn) {
        xorl(R(RDX), R(RDX));
        divq(R(RCX));
        if (op == TOK_PERCENT) movq(R(RDX), R(RAX));
        normalize(rt);
        return;
    }
    int lnorm = new_label(), ldone = new_label();
    cmpq(IMM(-1), R(RCX));
    jcc(CC_NE, lnorm);
    if (op == TOK_PERCENT) {
        xorl(R(RAX), R(RAX));
    } else {
        if (g_overflow_checked && facts_overflow_governs(e, subst_resolve)) {
            int64_t mn; double fv; bool isf;
            type_prop_value(conc(rt), "min", &mn, &fv, &isf);
            mov_imm_reg(mn, R(RDX));
            cmpq(R(RDX), R(RAX));
            overflow_fail_jump(e->loc, "divide", CC_E);
        }
        negq(R(RAX));
        normalize(rt);
    }
    jmp(ldone);
    label(lnorm);
    cqo();
    idivq(R(RCX));
    if (op == TOK_PERCENT) movq(R(RDX), R(RAX));
    normalize(rt);
    label(ldone);
}

/* A float leaf as an instruction's source operand: a float register local,
 * a fixed place, or a constant from the constant pool. */
static bool float_src(Expr *e, Opnd *o) {
    Type *t;
    double c;
    if (float_const_val(e, &c)) {
        *o = fconst(c, is_f32(e->type));
        return true;
    }
    while (e->kind == EXPR_GUARD) e = e->guard.body;
    return fixed_place(e, o, &t) && val_kind(t) == VK_FLOAT;
}

/* Evaluate two float operands: the left into %xmm0, and the right as the
 * instruction's source (float_src) when it is a leaf, else into %xmm1.
 * With want_reg the source must be a register: an instruction comparing
 * the other way round takes it as the destination. */
static Opnd gen_float_operands(Expr *l, Expr *r, bool want_reg) {
    Opnd o;
    if (float_src(r, &o) && (!want_reg || o.kind == OPND_XMM)) {
        gen_expr(l);
        return o;
    }
    gen_operands(l, r);
    return X(1);
}

/* Whether x / c is x * *recip for every x: c is a power of two, and both it
 * and its reciprocal are normal numbers (so the reciprocal is exact, and a
 * flush-to-zero mode treats both forms alike). */
static bool exact_reciprocal(Expr *c, bool f, double *recip) {
    double v;
    int ex;
    if (!float_const_val(c, &v) || fabs(frexp(v, &ex)) != 0.5) return false;
    double r = 1.0 / v;     /* exact in double: v is a power of two in range */
    if (f ? !isnormal((float)v) || !isnormal((float)r) : !isnormal(v) || !isnormal(r))
        return false;
    *recip = r;
    return true;
}

static void gen_float_binary(Expr *e) {
    int op = e->binary.op;
    bool f = is_f32(e->binary.left->type);
    double recip;
    if (op == TOK_SLASH && exact_reciprocal(e->binary.right, f, &recip)) {
        gen_expr(e->binary.left);
        sse(f ? SSE_MULSS : SSE_MULSD, fconst(recip, f), X(0));
        return;
    }
    SseOp ao = op == TOK_PLUS ? (f ? SSE_ADDSS : SSE_ADDSD)
             : op == TOK_MINUS ? (f ? SSE_SUBSS : SSE_SUBSD)
             : op == TOK_STAR ? (f ? SSE_MULSS : SSE_MULSD)
             : f ? SSE_DIVSS : SSE_DIVSD;
    if (op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR || op == TOK_SLASH) {
        Expr *l = e->binary.left, *r = e->binary.right;
        Opnd o;
        double c;
        if (float_src(r, &o)) {
            gen_expr(l);
            sse(ao, o, X(0));
            return;
        }
        bool comm = op == TOK_PLUS || op == TOK_STAR;
        /* commutative: a constant or fixed-place left operand read in place */
        if (comm && float_src(l, &o) && (float_const_val(l, &c) || call_free(r))) {
            gen_expr(r);
            sse(ao, o, X(0));
            return;
        }
        gen_expr(l);
        Opnd h = hold_push(r, true);
        gen_expr(r);
        if (comm) {
            sse(ao, h, X(0));           /* a spill slot holds the value in its low bytes */
        } else if (h.kind == OPND_XMM) {
            sse(ao, X(0), h);
            movaps(h, X(0));
        } else {
            movaps(X(0), X(1));
            movq(h, X(0));
            sse(ao, X(1), X(0));
        }
        hold_pop(h);
        return;
    }
    Opnd src = gen_float_operands(e->binary.left, e->binary.right, op == TOK_LT || op == TOK_LTEQ);
    SseOp uc = f ? SSE_UCOMISS : SSE_UCOMISD;
    switch (op) {
    case TOK_EQEQ:
        sse(uc, src, X(0)); setcc(CC_E, R(RAX)); setcc(CC_NP, R(RCX)); andb(R(RCX), R(RAX));
        break;
    case TOK_BANGEQ:
        sse(uc, src, X(0)); setcc(CC_NE, R(RAX)); setcc(CC_P, R(RCX)); orb(R(RCX), R(RAX));
        break;
    case TOK_GT: sse(uc, src, X(0)); setcc(CC_A, R(RAX)); break;
    case TOK_GTEQ: sse(uc, src, X(0)); setcc(CC_AE, R(RAX)); break;
    case TOK_LT: sse(uc, X(0), src); setcc(CC_A, R(RAX)); break;
    case TOK_LTEQ: sse(uc, X(0), src); setcc(CC_AE, R(RAX)); break;
    default:
        internal_error(e->loc, "float operator %s", token_kind_name(op));
        return;
    }
    movzbl(R(RAX), R(RAX));
}

/* %rax op= src for +, - and *. */
static void gen_arith(int op, Opnd src) {
    if (op == TOK_PLUS) addq(src, R(RAX));
    else if (op == TOK_MINUS) subq(src, R(RAX));
    else if (src.kind == OPND_IMM) imulq3(src.disp, R(RAX), R(RAX));
    else imulq(src, R(RAX));
}

/* Evaluate an integer operator's operands: the left into %rax, and the right
 * as the instruction's source, an immediate or a fixed place when it is a
 * leaf, else %rcx. */
static Opnd gen_int_operands(Expr *l, Expr *r) {
    Opnd o;
    if (leaf_src(r, &o)) {
        gen_expr(l);
        return o;
    }
    gen_operands(l, r);
    return R(RCX);
}

/* gen_int_operands for a commutative operator, which may leave the operands
 * the other way round: the right in %rax and the left as the source. That
 * reads a constant left operand as an immediate, a fixed-place one in place
 * when the right makes no call (so it cannot change the left), and a held
 * left value from its hold. *held: the source is that hold, which the
 * caller pops (hold_pop) after the instruction. */
static Opnd gen_int_operands_comm(Expr *l, Expr *r, bool *held) {
    Opnd o;
    int64_t v;
    *held = false;
    if (leaf_src(r, &o)) {
        gen_expr(l);
        return o;
    }
    if (leaf_src(l, &o) && (int_leaf(l, &v) || call_free(r))) {
        gen_expr(r);
        return o;
    }
    gen_expr(l);
    o = hold_push(r, false);
    gen_expr(r);
    *held = true;
    return o;
}

/* Compare two integer operands: the flags for cond_for's condition. */
static void gen_int_compare(Expr *l, Expr *r) {
    Opnd lr, o;
    Type *t;
    if (fixed_place(l, &lr, &t) && lr.kind == OPND_REG && leaf_src(r, &o)) {
        if (o.kind == OPND_IMM && o.disp == 0) testq(lr, lr);
        else cmpq(o, lr);
        return;
    }
    o = gen_int_operands(l, r);
    if (o.kind == OPND_IMM && o.disp == 0) testq(R(RAX), R(RAX));
    else cmpq(o, R(RAX));
}

/* %rax op= src for +, - and * of e (result type rt), with the overflow
 * check when one governs e. */
static void gen_int_arith(Expr *e, int op, Type *rt, Opnd src) {
    const char *what = op == TOK_PLUS ? "+" : op == TOK_MINUS ? "-" : "*";
    bool checked = g_overflow_checked && facts_overflow_governs(e, subst_resolve);
    if (checked && int_width(rt) == 8) {
        if (int_signed(rt)) {
            gen_arith(op, src);
            overflow_fail_jump(e->loc, what, CC_O);
        } else if (op == TOK_STAR) {
            src_to_rcx(src);
            mulq(R(RCX));
            overflow_fail_jump(e->loc, what, CC_O);
        } else {
            gen_arith(op, src);
            overflow_fail_jump(e->loc, what, CC_B);
        }
        return;
    }
    int k = 0;
    if (!checked && op == TOK_STAR && src.kind == OPND_IMM && src.disp > 1)
        while (k < 31 && src.disp != (int64_t)1 << k) k++;
    if (k > 0 && k < 31) shlq(IMM(k), R(RAX));
    else gen_arith(op, src);
    if (checked) {
        movq(R(RAX), R(RDX));
        normalize(rt);
        cmpq(R(RAX), R(RDX));
        overflow_fail_jump(e->loc, what, CC_NE);
    } else {
        normalize(rt);
    }
}

/* A comparison of values whose type has an order helper (emit_cmp_helper), from
 * what that returns. */
static void gen_helper_order(Expr *e, Type *t) {
    bool agg = val_kind(t) == VK_AGG;       /* else a bit-layout struct, an integer */
    gen_expr(e->binary.left);
    Snap l = snap_save(t);      /* the right operand may change the left's storage */
    gen_expr(e->binary.right);
    if (agg) {
        movq(R(RAX), R(RSI));
    } else {
        Snap r = snap_save(t);
        leaq(fp(r.slot), R(RSI));
        spill_pop();
    }
    leaq(fp(l.slot), R(RDI));
    if (!agg) spill_pop();
    call_sym(cmp_helper(t));
    switch (e->binary.op) {
    case TOK_LT:   cmpl(IMM(-1), R(RAX)); setcc(CC_E, R(RAX)); break;
    case TOK_GT:   cmpl(IMM(1), R(RAX)); setcc(CC_E, R(RAX)); break;
    case TOK_LTEQ: cmpl(IMM(0), R(RAX)); setcc(CC_LE, R(RAX)); break;
    case TOK_GTEQ: cmpl(IMM(1), R(RAX)); setcc(CC_BE, R(RAX)); break;
    default:                                /* compare: 2, neither, is 0 */
        movslq(R(RAX), R(RAX));
        xorl(R(RCX), R(RCX));
        cmpq(IMM(2), R(RAX));
        cmovq(CC_E, R(RCX), R(RAX));
        return;
    }
    movzbl(R(RAX), R(RAX));
}

/* compare(a, b) of two numbers or addresses: (a > b) - (a < b). */
static void gen_scalar_compare(Expr *e, Type *t) {
    Cond below;
    if (val_kind(t) == VK_FLOAT) {
        SseOp uc = is_f32(t) ? SSE_UCOMISS : SSE_UCOMISD;
        Opnd src = gen_float_operands(e->binary.left, e->binary.right, true);
        sse(uc, src, X(0));
        setcc(CC_A, R(RAX));
        sse(uc, X(0), src);
        below = CC_A;               /* false when either is a NaN, unlike CC_B */
    } else {
        gen_int_compare(e->binary.left, e->binary.right);
        setcc(int_signed(t) ? CC_G : CC_A, R(RAX));
        below = int_signed(t) ? CC_L : CC_B;
    }
    setcc(below, R(RCX));
    movzbl(R(RAX), R(RAX));
    movzbl(R(RCX), R(RCX));
    subq(R(RCX), R(RAX));
}

static void gen_binary_op(Expr *e) {
    int op = e->binary.op;
    Type *lt = conc(e->binary.left->type);
    Type *rt = conc(e->type);

    if ((op == TOK_EQEQ || op == TOK_BANGEQ) && needs_eq_func(lt)) {
        gen_expr(e->binary.left);
        Snap sn = snap_save(lt);   /* the right operand may change the left's storage */
        gen_expr(e->binary.right);
        movq(R(RAX), R(RSI));
        leaq(fp(sn.slot), R(RDI));
        call_sym(eq_helper(lt));
        movzbl(R(RAX), R(RAX));
        if (op == TOK_BANGEQ) xorl(IMM(1), R(RAX));
        return;
    }
    if (op_calls_cmp(op, lt)) { gen_helper_order(e, lt); return; }
    if (op == TOK_COMPARE) { gen_scalar_compare(e, lt); return; }
    if (val_kind(lt) == VK_FLOAT) { gen_float_binary(e); return; }

    if (op == TOK_AMPAMP || op == TOK_PIPEPIPE) {
        int lend = new_label();
        gen_expr(e->binary.left);
        testq(R(RAX), R(RAX));
        (op == TOK_AMPAMP ? jcc(CC_E, lend) : jcc(CC_NE, lend));
        gen_expr(e->binary.right);
        label(lend);
        return;
    }

    /* Pointer arithmetic. */
    Type *rtt = conc(e->binary.right->type);
    if ((op == TOK_PLUS || op == TOK_MINUS) &&
        (lt->kind == TYPE_POINTER || rtt->kind == TYPE_POINTER)) {
        gen_operands(e->binary.left, e->binary.right);
        if (lt->kind == TYPE_POINTER && rtt->kind == TYPE_POINTER) {
            int64_t es = ty_size(lt->pointer.pointee);
            subq(R(RCX), R(RAX));
            if (es > 1) { movq(IMM(es), R(RCX)); cqo(); idivq(R(RCX)); }
            return;
        }
        if (lt->kind == TYPE_POINTER) {
            int64_t es = ty_size(lt->pointer.pointee);
            scale_reg(es, RCX);
            (op == TOK_PLUS ? addq(R(RCX), R(RAX)) : subq(R(RCX), R(RAX)));
        } else {
            int64_t es = ty_size(rtt->pointer.pointee);
            scale_reg(es, RAX);
            addq(R(RCX), R(RAX));
        }
        return;
    }

    int cc = cond_for(op, int_signed(lt));
    if (cc >= 0) {
        gen_int_compare(e->binary.left, e->binary.right);
        setcc((Cond)cc, R(RAX));
        movzbl(R(RAX), R(RAX));
        return;
    }

    switch (op) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: {
        bool held = false;
        Opnd src = op == TOK_MINUS ? gen_int_operands(e->binary.left, e->binary.right)
                                   : gen_int_operands_comm(e->binary.left, e->binary.right, &held);
        gen_int_arith(e, op, rt, src);
        if (held) hold_pop(src);
        return;
    }
    case TOK_SLASH: case TOK_PERCENT:
        gen_divmod(e, rt);
        return;
    case TOK_AMP: case TOK_PIPE: case TOK_CARET: {
        bool held;
        Opnd src = gen_int_operands_comm(e->binary.left, e->binary.right, &held);
        (op == TOK_AMP ? andq(src, R(RAX)) : (op == TOK_PIPE ? orq(src, R(RAX)) : xorq(src, R(RAX))));
        if (held) hold_pop(src);
        return;
    }
    case TOK_LTLT: case TOK_GTGT: {

        int bits = int_width(rt) * 8;
        int64_t n;
        Opnd count = R(RCX);
        if (int_leaf(e->binary.right, &n)) {
            gen_expr(e->binary.left);
            count = IMM(n & (bits - 1));
        } else {
            gen_operands(e->binary.left, e->binary.right);
            andl(IMM(bits - 1), R(RCX));
        }
        if (op == TOK_LTLT) {
            shlq(count, R(RAX));
            normalize(rt);
        } else {
            (int_signed(rt) ? sarq(count, R(RAX)) : shrq(count, R(RAX)));
        }
        return;
    }
    default:
        internal_error(e->loc, "binary operator %s", token_kind_name(op));
    }
}

/* In a generic instance, widen the operands of e to their common type for
 * the operation; binary_unwiden puts the originals back. */
static void binary_widen(Expr *e, Expr *unw[2]) {
    unw[0] = unw[1] = NULL;
    if (g_subst && e->binary.op != TOK_LTLT && e->binary.op != TOK_GTGT) {
        Type *common = type_common_numeric(subst_resolve(e->binary.left->type),
                                           subst_resolve(e->binary.right->type));
        unw[0] = widen_for_instance(&e->binary.left, common);
        unw[1] = widen_for_instance(&e->binary.right, common);
    }
}

static void binary_unwiden(Expr *e, Expr *unw[2]) {
    if (unw[0]) e->binary.left = unw[0];
    if (unw[1]) e->binary.right = unw[1];
}

static void gen_binary(Expr *e) {
    Expr *unw[2];
    binary_widen(e, unw);
    gen_binary_op(e);
    binary_unwiden(e, unw);
}

/* ---- Unary operators ---- */

static void gen_unary_prefix(Expr *e) {
    int op = e->unary_prefix.op;
    Type *rt = conc(e->type);
    if (op == TOK_AMP) {
        /* A static function's value is already its constant's address. */
        if (fn_static_target(e->unary_prefix.operand)) { gen_static_fn_value(e->unary_prefix.operand); return; }
        gen_addr(e->unary_prefix.operand);
        return;
    }
    if (op == TOK_STAR) {
        gen_expr(e->unary_prefix.operand);
        load_val(e->type, M(RAX, 0));
        return;
    }
    gen_expr(e->unary_prefix.operand);
    switch (op) {
    case TOK_MINUS:
        if (val_kind(rt) == VK_FLOAT) {
            if (is_f32(rt)) { movd(X(0), R(RAX)); xorl(IMM(0x80000000), R(RAX)); movd(R(RAX), X(0)); }
            else { movq(X(0), R(RAX)); btcq(63, R(RAX)); movq(R(RAX), X(0)); }
            return;
        }
        if (g_overflow_checked && facts_overflow_governs(e, subst_resolve)) {
            if (int_width(rt) == 8 && int_signed(rt)) {
                negq(R(RAX));
                overflow_fail_jump(e->loc, "negation", CC_O);
            } else {
                negq(R(RAX));
                movq(R(RAX), R(RDX));
                normalize(rt);
                cmpq(R(RAX), R(RDX));
                overflow_fail_jump(e->loc, "negation", CC_NE);
            }
            return;
        }
        negq(R(RAX));
        normalize(rt);
        return;
    case TOK_BANG:
        xorl(IMM(1), R(RAX));
        return;
    case TOK_TILDE:
        notq(R(RAX));
        normalize(rt);
        return;
    default:
        internal_error(e->loc, "unary operator %s", token_kind_name(op));
    }
}

/* Move the current value (of the function's return type) into the return
 * registers, or through the hidden pointer. */
static void move_to_return_regs(void) {
    Type *t = g_fn_ret;
    switch (val_kind(t)) {
    case VK_INT: normalize(t); return;
    case VK_FLOAT: case VK_VOID: return;
    case VK_AGG: break;
    }
    Abi a = abi_classify(t);
    if (a.n == -1) {
        movq(fp(g_hidden_ret), R(RDI));
        copy_mem(RDI, 0, RAX, 0, ty_size(t));
        movq(fp(g_hidden_ret), R(RAX));
        return;
    }
    movq(R(RAX), R(R11));
    int ni = 0, ns = 0;
    for (int k = 0; k < a.n; k++) {
        if (a.cls[k] == 'I') movq(M(R11, 8 * k), R(ni++ ? RDX : RAX));
        else movq(M(R11, 8 * k), X(ns++ ? 1 : 0));
    }
}

/* Build a function's "none" or "err(code)" failure return in place: the code
 * (for a result) is in %ecx. Leaves the value as move_to_return_regs wants. */
static void gen_failure_value(Type *ret) {
    ret = conc(ret);
    if (ret->kind == TYPE_RESULT) {
        int32_t t = temp_alloc(ret);
        int32_t code = slot_alloc(8, 8);
        movq(R(RCX), fp(code));      /* a large zero fill clobbers %rcx */
        zero_mem(RBP, t, ty_size(ret));
        movq(fp(code), R(RCX));
        movl(R(RCX), fp(t + result_err_off(ret)));
        leaq(fp(t), R(RAX));
    } else if (is_null_sentinel(ret)) {
        xorl(R(RAX), R(RAX));
    } else {
        int32_t t = temp_alloc(ret);
        zero_mem(RBP, t, ty_size(ret));
        leaq(fp(t), R(RAX));
    }
}

static void gen_unary_postfix(Expr *e) {
    Type *ot = conc(e->unary_postfix.operand->type);
    if (e->unary_postfix.op == TOK_BANG) {
        char *text = e->unary_postfix.expr_text
            ? fmt_escape(e->unary_postfix.expr_text, e->unary_postfix.expr_text_len) : str_dup("");
        gen_expr(e->unary_postfix.operand);
        if (ot->kind == TYPE_RESULT) {
            /* Under --backtraces with declared errors, the code's name too. */
            bool named = g_backtraces && error_code_count() > 0;
            char *rest = str_sprintf(named ? "unwrap failed: %s (error code %%lld%%s%%s)\n"
                                           : "unwrap failed: %s (error code %%lld)\n", text);
            int m = msg_label(e->loc, rest);
            free(rest);
            int l = fail_begin();
            movslq(M(RAX, result_err_off(ot)), R(RDX));
            if (named) {
                /* %rcx, %r8: ": " and the name, or "" and "" for a code with none */
                int lnone = new_label();
                leaq(RIPREL(cstr_label(""), 0), R(RCX));
                movq(R(RCX), R(R8));
                movq(R(RDX), R(RAX));
                subq(IMM(FC_ERROR_CODE_BASE), R(RAX));
                cmpq(IMM(error_code_count()), R(RAX));
                jcc(CC_AE, lnone);
                shlq(IMM(4), R(RAX));
                leaq(RIPREL(errnames_label(), 0), R(R8));
                movq(MI(R8, RAX, 1, 0), R(R8));
                leaq(RIPREL(cstr_label(": "), 0), R(RCX));
                label(lnone);
            }
            fail_end(m);
            cmpl(IMM(0), M(RAX, result_err_off(ot)));
            jcc(CC_NE, l);
            Type *in = conc(ot->result.inner);
            if (in && in->kind != TYPE_VOID) {
                load_val(in, M(RAX, 0));
            }
        } else {
            char *rest = str_sprintf("unwrap failed: %s\n", text);
            int l = fail_simple(e->loc, rest);
            free(rest);
            if (is_null_sentinel(ot)) {
                testq(R(RAX), R(RAX));
                jcc(CC_E, l);
            } else {
                cmpb(IMM(0), M(RAX, ty_size(ot->option.inner)));
                jcc(CC_E, l);
                load_val(ot->option.inner, M(RAX, 0));
            }
        }
        free(text);
        return;
    }
    /* x? : on failure, run every pending defer and return the failure at
     * the function's return type. */
    gen_expr(e->unary_postfix.operand);
    int lok = new_label();
    if (ot->kind == TYPE_RESULT) {
        movl(M(RAX, result_err_off(ot)), R(RCX));
        testl(R(RCX), R(RCX));
        jcc(CC_E, lok);
    } else if (is_null_sentinel(ot)) {
        testq(R(RAX), R(RAX));
        jcc(CC_NE, lok);
    } else {
        cmpb(IMM(0), M(RAX, ty_size(ot->option.inner)));
        jcc(CC_NE, lok);
    }
    /* The failure branch. */
    if (has_pending_defers()) {
        int32_t s = spill_push();
        movq(R(RCX), fp(s));
        emit_defers_to_func();
        movq(fp(s), R(RCX));
        spill_pop();
    }
    gen_failure_value(e->unary_postfix.prop_fn_ret ? e->unary_postfix.prop_fn_ret : g_fn_ret);
    move_to_return_regs();
    jmp(g_ret_label);
    label(lok);
    if (ot->kind == TYPE_RESULT) {
        Type *in = conc(ot->result.inner);
        if (in && in->kind != TYPE_VOID) {
            load_val(in, M(RAX, 0));
        }
    } else if (!is_null_sentinel(ot)) {
        load_val(ot->option.inner, M(RAX, 0));
    }
}

/* ================================================================
 * Calls (System V)
 * ================================================================ */

typedef struct {
    Type *type;     /* concrete type as passed */
    int32_t slot;   /* frame offset: an 8-byte scalar, or the aggregate's bytes */
    bool zero;      /* the constant 0 (a null context) */
    Expr *leaf;     /* a scalar read when the call is made (arg_at_call) */
    bool in_acc;    /* the last one evaluated, left in %rax or %xmm0: a scalar, or the
                     * address of an aggregate that travels in memory */
} CallArg;

typedef struct {
    const char *sym;    /* direct target; NULL: indirect through fn_slot */
    bool plt;           /* a C library function */
    bool shim;          /* a function from a local header: through its shim pointer */
    int32_t fn_slot;
    bool variadic;
    Type *ret;
    bool tail;
} CallSpec;

static const Reg IREG[6] = { RDI, RSI, RDX, RCX, R8, R9 };

static bool assign_pred(Expr *e, void *ctx) {
    (void)ctx;
    return e->kind == EXPR_ASSIGN || expr_any_child(e, assign_pred, NULL);
}

static HMap g_addr_taken;          /* locals whose address is taken: name -> 1 */
static bool g_addr_known;           /* g_addr_taken is filled for this function */

/* Whether the argument the call evaluates at `turn` can be read when the call
 * is made instead: a constant, or a scalar local whose address is not taken (so no
 * call can change it) and which no later argument assigns. */
static bool arg_at_call(Expr *call, int turn) {
    Expr *a = call->call.args[call_eval_arg(call, turn)];
    ValKind k = val_kind(a->type);
    int64_t v;
    Opnd m;
    Type *t;
    if (k == VK_INT && int_leaf(a, &v)) return true;
    Expr *b = a;
    while (b->kind == EXPR_GUARD || b->kind == EXPR_CAST)
        b = b->kind == EXPR_GUARD ? b->guard.body : b->cast.operand;
    double c;
    if (k == VK_FLOAT && float_const_val(a, &c)) return true;
    if (b->kind != EXPR_IDENT || !b->ident.is_local || !g_addr_known) return false;
    if (k != VK_INT && k != VK_FLOAT) return false;
    if (!fixed_place(a, &m, &t) || val_kind(t) != k) return false;
    const char *name = b->ident.codegen_name ? b->ident.codegen_name : b->ident.name;
    if (hmap_get(&g_addr_taken, name, strlen(name))) return false;
    for (int j = turn + 1; j < call->call.arg_count; j++)
        if (assign_pred(call->call.args[call_eval_arg(call, j)], NULL)) return false;
    return true;
}

/* Evaluate an argument into a fresh slot, or not at all when it is read at
 * the call (at_call), or into %rax or %xmm0 when it is the last argument
 * evaluated (last): then nothing can change an aggregate before it is passed. Returns true when it took a spill slot (the caller pops
 * it after the call). */
static bool eval_arg(Expr *a, CallArg *ca, bool at_call, bool last) {
    Type *t = conc(a->type);
    ca->type = t;
    ca->zero = false;
    ca->slot = 0;
    ca->leaf = NULL;
    ca->in_acc = false;
    if (at_call) { ca->leaf = a; return false; }
    gen_expr(a);
    if (last && (val_kind(t) == VK_INT || val_kind(t) == VK_FLOAT ||
                 (val_kind(t) == VK_AGG && abi_classify(t).n == -1))) {
        ca->in_acc = true;
        return false;
    }
    switch (val_kind(t)) {
    case VK_INT: ca->slot = spill_push(); movq(R(RAX), fp(ca->slot)); return true;
    case VK_FLOAT: ca->slot = spill_push(); movq(X(0), fp(ca->slot)); return true;
    case VK_AGG:
        ca->slot = temp_alloc(t);
        copy_mem(RBP, ca->slot, RAX, 0, ty_size(t));
        return false;
    case VK_VOID: return false;
    }
    return false;
}

/* Emit the call. With cs->tail, the call becomes a jump when its arguments
 * all travel in registers; returns whether it did. */
static bool emit_call(CallSpec *cs, CallArg *args, int n) {
    Abi ra = abi_classify(cs->ret);
    bool mem_ret = ra.n == -1;
    int ni = mem_ret ? 1 : 0, ns = 0;
    int *where = xcalloc((size_t)(n > 0 ? n : 1), sizeof(int));
    int64_t *soff = xcalloc((size_t)(n > 0 ? n : 1), sizeof(int64_t));
    Abi *ab = xcalloc((size_t)(n > 0 ? n : 1), sizeof(Abi));
    int64_t stack = 0;
    for (int i = 0; i < n; i++) {
        ab[i] = args[i].zero ? (Abi){ 1, { 'I', 0 } } : abi_classify(args[i].type);
        if (ab[i].n == 0) { where[i] = 0; continue; }
        if (ab[i].n > 0) {
            int ci = 0, cS = 0;
            for (int k = 0; k < ab[i].n; k++) { if (ab[i].cls[k] == 'I') ci++; else cS++; }
            if (ni + ci <= 6 && ns + cS <= 8) { where[i] = 1; ni += ci; ns += cS; continue; }
        }
        where[i] = 2;
        int64_t size = args[i].zero ? 8 : ty_size(args[i].type);
        int64_t al = args[i].zero ? 8 : ty_align(args[i].type);
        if (al < 8) al = 8;
        stack = align_up(stack, al);
        soff[i] = stack;
        stack += align_up(size, 8);
    }
    int64_t total = align_up(stack, 16);
    bool tail = cs->tail && total == 0 && (!mem_ret || g_hidden_ret);
    int32_t res = 0;
    if (mem_ret && !tail) res = temp_alloc(cs->ret);
    if (g_hold_n) internal_error((SrcLoc){0}, "a call while a value is held in a register");
    if (total) subq(IMM(total), R(RSP));
    /* Stack arguments first, through %r11, which leaves the value in %rax or
     * %xmm0 (in_acc) alone. */
    for (int i = 0; i < n; i++) {
        if (where[i] != 2) continue;
        Opnd at = M(RSP, soff[i]);
        if (args[i].zero) { movq(IMM(0), at); continue; }
        ValKind k = val_kind(args[i].type);
        if (args[i].in_acc && k == VK_AGG) {
            copy_mem(RSP, soff[i], RAX, 0, ty_size(args[i].type));
            continue;
        }
        if (args[i].in_acc) { (k == VK_FLOAT ? movq(X(0), at) : movq(R(RAX), at)); continue; }
        if (args[i].leaf && k == VK_INT) { leaf_to(args[i].leaf, R11); movq(R(R11), at); continue; }
        if (args[i].leaf) {
            Expr *lf = args[i].leaf;
            Opnd m;
            Type *ft;
            while (lf->kind == EXPR_GUARD) lf = lf->guard.body;
            if (lf->kind == EXPR_FLOAT_LIT) {
                double d = lf->float_lit.value;
                if (is_f32(args[i].type)) { float f = (float)d; uint32_t b; memcpy(&b, &f, 4); movl(IMM(b), R(R11)); }
                else { uint64_t b; memcpy(&b, &d, 8); movabsq((int64_t)b, R(R11)); }
            } else if (fixed_place(lf, &m, &ft)) {
                (is_f32(ft) ? movl(m, R(R11)) : movq(m, R(R11)));
            }
            movq(R(R11), at);
            continue;
        }
        if (k == VK_AGG)
            copy_mem(RSP, soff[i], RBP, args[i].slot, align_up(ty_size(args[i].type), 8));
        else {
            movq(fp(args[i].slot), R(R11));
            movq(R(R11), at);
        }
    }
    /* Register arguments: the one in %rax or %xmm0 first, since loading the
     * others may use those. */
    int *reg = xcalloc((size_t)(n > 0 ? n : 1), sizeof(int));
    ni = mem_ret ? 1 : 0;
    ns = 0;
    for (int i = 0; i < n; i++) {
        if (where[i] != 1) continue;
        if (args[i].zero) { reg[i] = ni++; continue; }
        ValKind k = val_kind(args[i].type);
        if (k == VK_INT) { reg[i] = ni++; continue; }
        if (k == VK_FLOAT) { reg[i] = ns++; continue; }
        for (int q = 0; q < ab[i].n; q++) (ab[i].cls[q] == 'I' ? ni++ : ns++);
    }
    for (int i = 0; i < n; i++) {
        if (where[i] != 1 || !args[i].in_acc) continue;
        if (val_kind(args[i].type) == VK_FLOAT) { if (reg[i]) movaps(X(0), X(reg[i])); }
        else movq(R(RAX), R(IREG[reg[i]]));
    }
    ni = mem_ret ? 1 : 0;
    ns = 0;
    for (int i = 0; i < n; i++) {
        if (where[i] != 1) continue;
        if (args[i].zero) { xorl(R(IREG[ni]), R(IREG[ni])); ni++; continue; }
        ValKind k = val_kind(args[i].type);
        if (args[i].in_acc) { (k == VK_FLOAT ? ns++ : ni++); continue; }
        if (args[i].leaf) {
            if (k == VK_FLOAT) float_leaf_to(args[i].leaf, ns++);
            else leaf_to(args[i].leaf, IREG[ni++]);
            continue;
        }
        if (k == VK_INT) { movq(fp(args[i].slot), R(IREG[ni++])); continue; }
        if (k == VK_FLOAT) { movq(fp(args[i].slot), X(ns++)); continue; }
        for (int q = 0; q < ab[i].n; q++) {
            if (ab[i].cls[q] == 'I') movq(fp(args[i].slot + 8 * q), R(IREG[ni++]));
            else movq(fp(args[i].slot + 8 * q), X(ns++));
        }
    }
    free(reg);
    if (mem_ret) {
        if (tail) movq(fp(g_hidden_ret), R(RDI));
        else leaq(fp(res), R(RDI));
    }
    if (!cs->sym) movq(fp(cs->fn_slot), R(R11));
    if (cs->variadic) movl(IMM(ns), R(RAX));
    free(where); free(soff); free(ab);
    if (tail) {
        restore_saved();
        leave();
        x_cfi(g_cur, CFI_LEFT);
        if (!cs->sym) jmp_ind(R(R11));
        else if (cs->shim) jmp_ind(RIPREL(xp_sym(shim_ref(cs->sym)), 0));
        else if (cs->plt) jmp_plt(cs->sym);
        else jmp_sym(cs->sym);
        x_cfi(g_cur, CFI_RESTORE);
        return true;
    }
    if (!cs->sym) call_ind(R(R11));
    else if (cs->shim) call_ind(RIPREL(xp_sym(shim_ref(cs->sym)), 0));
    else if (cs->plt) call_plt(cs->sym);
    else call_sym(cs->sym);
    if (total) addq(IMM(total), R(RSP));
    switch (val_kind(cs->ret)) {
    case VK_INT: normalize(cs->ret); break;
    case VK_FLOAT: case VK_VOID: break;
    case VK_AGG:
        if (mem_ret) { leaq(fp(res), R(RAX)); break; }
        if (ra.n == 0) { int32_t t = slot_alloc(8, 8); leaq(fp(t), R(RAX)); break; }
        {
            int32_t t = temp_alloc(cs->ret);
            int ii = 0, ss = 0;
            for (int q = 0; q < ra.n; q++) {
                if (ra.cls[q] == 'I') movq(R(ii++ ? RDX : RAX), fp(t + 8 * q));
                else movq(X(ss++ ? 1 : 0), fp(t + 8 * q));
            }
            leaq(fp(t), R(RAX));
        }
        break;
    }
    return false;
}

/* A runtime library call with arguments already in registers. */
static void call_c(const char *sym) {
    if (g_hold_n) internal_error((SrcLoc){0}, "a call to %s while a value is held in a register", sym);
    call_plt(sym);
}

static const char *resolve_direct_name(Expr *e) {
    Expr *callee = e->call.func;
    const char *fn_name = e->call.mangled_name;
    if (!fn_name && e->call.type_arg_count > 0) {
        if (e->call.resolved_callee)
            fn_name = instance_fn_name(e->call.resolved_callee, e->call.type_args,
                                       e->call.type_arg_count, e->loc);
    }
    if (!fn_name) {
        if (callee->kind == EXPR_IDENT)
            fn_name = callee->ident.codegen_name ? callee->ident.codegen_name : callee->ident.name;
        else if (callee->kind == EXPR_FIELD && callee->field.codegen_name)
            fn_name = callee->field.codegen_name;
    }
    return fn_name;
}

static ExternProtocol call_protocol(Expr *e) {
    Symbol *s = e->call.resolved_callee;
    if (s && s->kind == DECL_EXTERN && s->decl) return s->decl->ext.protocol;
    return EXT_PROTO_NONE;
}

/* Whether `return e` may become a jump. */
static bool tail_compatible(Expr *e) {
    if (e->kind != EXPR_CALL) return false;
    if (e->call.func->kind == EXPR_FIELD && e->call.func->field.is_variant_constructor) return false;
    if (e->call.is_extern_call && call_protocol(e) > EXT_PROTO_ERROR) return false;
    Type *a = conc(e->type), *b = conc(g_fn_ret);
    if (type_valueless(a) && type_valueless(b)) return a->kind == b->kind;
    return type_eq_ignore_const(a, b);
}

static void gen_protocol_wrap(Expr *e, ExternProtocol proto, Type *ret) {
    ret = conc(ret);
    Type *pay = conc(ret->result.inner);
    bool pay_void = !pay || pay->kind == TYPE_VOID;
    int32_t t = temp_alloc(ret);
    int32_t code = t + result_err_off(ret);
    int32_t raw = slot_alloc(8, 8);
    movq(R(RAX), fp(raw));         /* a large zero fill clobbers %rax */
    zero_mem(RBP, t, ty_size(ret));
    movq(fp(raw), R(RAX));
    if (proto == EXT_PROTO_STATUS) {
        movl(R(RAX), fp(code));
        leaq(fp(t), R(RAX));
        return;
    }
    if (proto == EXT_PROTO_NEG_ERRNO || proto == EXT_PROTO_HRESULT) {
        int lok = new_label(), ld = new_label();
        testq(R(RAX), R(RAX));
        jcc(CC_NS, lok);
        movl(R(RAX), fp(code));
        jmp(ld);
        label(lok);
        if (!pay_void) store_val(pay, RBP, t);
        label(ld);
        leaq(fp(t), R(RAX));
        return;
    }
    if (proto == EXT_PROTO_ERRNO_NEG1 || proto == EXT_PROTO_ERRNO_NULL) {
        int lok = new_label(), ld = new_label();
        if (proto == EXT_PROTO_ERRNO_NULL) testq(R(RAX), R(RAX));
        else cmpq(IMM(-1), R(RAX));
        jcc(CC_NE, lok);
        call_c("__errno_location");
        movl(M(RAX, 0), R(RAX));
        int l = fail_simple(e->loc, "err() with code 0 (0 is the ok tag; error codes must be non-zero)\n");
        testl(R(RAX), R(RAX));
        jcc(CC_E, l);
        movl(R(RAX), fp(code));
        jmp(ld);
        label(lok);
        if (!pay_void) store_val(pay, RBP, t);
        label(ld);
        leaq(fp(t), R(RAX));
        return;
    }
    internal_error(e->loc, "error protocol not supported on this target");
}

typedef struct FnSpec {
    const char *sym;
    bool global;
    Param *params;
    int nparams;
    Type *ret;
    bool has_ctx;
    Expr **body;
    int body_count;
    Expr *lambda;       /* a lifted lambda: its captures and self binding */
    bool is_main;
    bool self_tail;     /* a call in it may start the body over (is_self_tail) */
    const char *disp;   /* --backtraces: its name in a frame, or NULL to leave it out */
    SrcLoc def;         /* and where it is defined */
    const char *dbg_name; /* -g: its name for a debugger, when not disp: a generic
                             instance's is its template's, as C++'s are */
} FnSpec;

static int32_t value_to_slot(Type *t);
static void stack_restore(int32_t sp);

/* A tail call the function makes of itself (is_self_tail): the parameters take
 * the arguments, all evaluated first, and the body starts over. */
static void gen_self_tail(Expr *e) {
    int n = e->call.arg_count;
    int32_t *slot = xcalloc((size_t)n + 1, sizeof(int32_t));
    for (int k = 0; k <= n; k++) {
        /* The last to be evaluated goes straight to its parameter; then the
         * others follow from their slots. */
        for (int j = k < n ? k : 0; j < (k < n ? k + 1 : n - 1); j++) {
            int i = call_eval_arg(e, j);
            Param *p = &g_self->params[i];
            const char *name = p->codegen_name ? p->codegen_name : p->name;
            Type *pt = conc(p->type);
            Opnd home;
            if (k < n) {
                Expr *a = e->call.args[i];
                if (a->kind == EXPR_IDENT && a->ident.is_local && a->ident.codegen_name &&
                    strcmp(a->ident.codegen_name, name) == 0) continue;     /* as it is */
                Expr *unw = g_subst ? widen_for_instance(&e->call.args[i], instance_arg_target(e, i))
                                    : NULL;
                gen_expr(e->call.args[i]);
                if (unw) e->call.args[i] = unw;
                if (val_kind(pt) == VK_VOID) continue;
                if (k < n - 1) { slot[i] = value_to_slot(pt); continue; }
            } else if (!slot[i]) {
                continue;
            }
            if (!local_find(name, &home)) continue;
            switch (val_kind(pt)) {
            case VK_AGG:
                if (k < n) copy_mem(RBP, home.disp, RAX, 0, ty_size(pt));
                else copy_mem(RBP, home.disp, RBP, slot[i], ty_size(pt));
                break;
            case VK_FLOAT:
                if (k == n) movq(fp(slot[i]), X(0));
                if (home.kind == OPND_XMM) movaps(X(0), home);
                else movq(X(0), home);
                break;
            default:
                if (k == n) movq(fp(slot[i]), R(RAX));
                movq(R(RAX), home);
                break;
            }
        }
    }
    free(slot);
    stack_restore(g_self_sp);
    jmp(g_self_label);
}

static bool gen_call(Expr *e, bool want_tail) {
    Expr *fn = e->call.func;
    if (e->call.is_self_tail) {
        const char *name = e->call.is_indirect ? NULL : resolve_direct_name(e);
        if (e->call.is_indirect ? g_self->lambda != NULL
                                : name && !g_self->lambda && strcmp(name, g_self->sym) == 0) {
            gen_self_tail(e);
            return true;
        }
    }
    if (fn->kind == EXPR_FIELD && fn->field.is_variant_constructor) {
        Type *ut = conc(e->type);
        Layout *L = agg_layout(ut);
        int idx = union_variant_index(ut, fn->field.name);
        int32_t t = temp_alloc(ut);
        zero_mem(RBP, t, L->size);
        gen_expr(e->call.args[0]);
        Type *pt = union_variant_payload(ut, fn->field.name);
        store_val(pt ? pt : e->call.args[0]->type, RBP, t + L->payload_off);
        movl(IMM(idx), fp(t));
        leaq(fp(t), R(RAX));
        return false;
    }
    Type *ft = conc(fn->type);
    int n = e->call.arg_count;
    Expr **unw = NULL;
    if (g_subst && n > 0) {
        unw = xcalloc((size_t)n, sizeof(Expr*));
        for (int i = 0; i < n; i++)
            unw[i] = widen_for_instance(&e->call.args[i], instance_arg_target(e, i));
    }
    CallArg *args = xcalloc((size_t)n + 1, sizeof(CallArg));
    bool *at = xcalloc((size_t)n + 1, sizeof(bool));
    int last = -1;          /* the last argument evaluated in its turn */
    for (int k = 0; k < n; k++) {
        int i = call_eval_arg(e, k);
        Type *pt = (e->call.is_extern_call && ft && ft->kind == TYPE_FUNC && i < ft->func.param_count)
            ? conc(ft->func.param_types[i]) : NULL;
        bool own = e->call.is_extern_call && !pt && is_f32(e->call.args[i]->type);
        at[i] = !own && arg_at_call(e, k);    /* `own`: the C forms below */
        if (!at[i]) last = i;
    }
    int nspill = 0;
    CallSpec cs = { 0 };
    cs.ret = conc(e->type);
    cs.tail = want_tail;
    bool did_tail = false;
    if (e->call.is_indirect) {
        gen_expr(fn);
        bool c_fn = ft->kind == TYPE_C_FUNC;    /* in %rax, and takes no context */
        int32_t fs = slot_alloc(c_fn ? 8 : 16, 8);
        if (c_fn) movq(R(RAX), fp(fs));
        else copy_mem(RBP, fs, RAX, 0, 16);
        for (int k = 0; k < n; k++) {
            int i = call_eval_arg(e, k);
            nspill += eval_arg(e->call.args[i], &args[i], at[i], i == last);
        }
        if (!c_fn) {
            args[n].type = type_any_ptr();
            args[n].slot = fs + 8;
        }
        cs.fn_slot = fs;
        did_tail = emit_call(&cs, args, c_fn ? n : n + 1);
    } else {
        const char *name = resolve_direct_name(e);
        if (!name) { internal_error(e->loc, "unresolved callee"); free(args); return false; }
        if (e->call.is_extern_call) {
            for (int i = 0; i < n; i++) {
                Type *pt = (ft && ft->kind == TYPE_FUNC && i < ft->func.param_count)
                    ? conc(ft->func.param_types[i]) : NULL;
                Expr *a = e->call.args[i];
                if (!pt && is_f32(a->type)) {
                    /* A variadic float travels as double. */
                    gen_expr(a);
                    cvtss2sd(X(0), X(0));
                    args[i].type = type_float64();
                    args[i].slot = slot_alloc(8, 8);
                    movq(X(0), fp(args[i].slot));
                } else {
                    nspill += eval_arg(a, &args[i], at[i], i == last);
                }
            }
            cs.sym = name;
            cs.plt = true;
            cs.shim = e->call.resolved_callee && extern_via_shim(e->call.resolved_callee->decl);
            cs.variadic = ft && ft->kind == TYPE_FUNC && ft->func.is_variadic;
            ExternProtocol proto = call_protocol(e);
            if (proto > EXT_PROTO_ERROR && cs.ret->kind == TYPE_RESULT) {
                Type *pay = conc(cs.ret->result.inner);
                Type *rt = cs.ret;
                cs.ret = (!pay || pay->kind == TYPE_VOID) ? type_int32() : pay;
                cs.tail = false;
                emit_call(&cs, args, n);
                gen_protocol_wrap(e, proto, rt);
            } else {
                did_tail = emit_call(&cs, args, n);
            }
        } else {
            for (int k = 0; k < n; k++) {
                int i = call_eval_arg(e, k);
                nspill += eval_arg(e->call.args[i], &args[i], at[i], i == last);
            }
            args[n].zero = true;
            args[n].type = type_any_ptr();
            cs.sym = name;
            did_tail = emit_call(&cs, args, n + 1);
        }
    }
    while (nspill-- > 0) spill_pop();
    free(args);
    free(at);
    for (int i = 0; unw && i < n; i++)
        if (unw[i]) e->call.args[i] = unw[i];
    free(unw);
    return did_tail;
}

/* ================================================================
 * Casts
 * ================================================================ */

typedef struct { double lo, hi; int64_t imin, imax; } F2i;

static F2i f2i_info(Type *t) {
    switch (conc(t)->kind) {
    case TYPE_INT8:  return (F2i){ -128.0, 128.0, INT8_MIN, INT8_MAX };
    case TYPE_INT16: return (F2i){ -32768.0, 32768.0, INT16_MIN, INT16_MAX };
    case TYPE_INT32: return (F2i){ -2147483648.0, 2147483648.0, INT32_MIN, INT32_MAX };
    case TYPE_INT64: case TYPE_ISIZE:
        return (F2i){ -9223372036854775808.0, 9223372036854775808.0, INT64_MIN, INT64_MAX };
    case TYPE_UINT8:  return (F2i){ 0.0, 256.0, 0, UINT8_MAX };
    case TYPE_UINT16: return (F2i){ 0.0, 65536.0, 0, UINT16_MAX };
    case TYPE_UINT32: return (F2i){ 0.0, 4294967296.0, 0, (int64_t)UINT32_MAX };
    default: return (F2i){ 0.0, 18446744073709551616.0, 0, -1 };   /* u64, usize */
    }
}

static void dbl_to_xmm1(double v) { float_const_to(v, false, 1); }

/* Truncate the double in %xmm0 (in range for `to`) into %rax. */
static void cvt_double_to_int(Type *to) {
    Type *t = conc(to);
    if (t->kind == TYPE_UINT64 || t->kind == TYPE_USIZE) {
        int lbig = new_label(), ld = new_label();
        dbl_to_xmm1(9223372036854775808.0);
        ucomisd(X(1), X(0));
        jcc(CC_AE, lbig);
        cvttsd2siq(X(0), R(RAX));
        jmp(ld);
        label(lbig);
        subsd(X(1), X(0));
        cvttsd2siq(X(0), R(RAX));
        btcq(63, R(RAX));
        label(ld);
        return;
    }
    cvttsd2siq(X(0), R(RAX));
    normalize(t);
}

static void gen_float_to_int(Type *from, Type *to, bool saturate) {
    if (is_f32(from)) cvtss2sd(X(0), X(0));
    if (!saturate) { cvt_double_to_int(to); return; }
    F2i fi = f2i_info(to);
    int lnan = new_label(), llo = new_label(), lhi = new_label(), ld = new_label();
    ucomisd(X(0), X(0));
    jcc(CC_P, lnan);
    dbl_to_xmm1(fi.lo);
    ucomisd(X(1), X(0));
    jcc(CC_B, llo);
    dbl_to_xmm1(fi.hi);
    ucomisd(X(1), X(0));
    jcc(CC_AE, lhi);
    cvt_double_to_int(to);
    jmp(ld);
    label(lnan);
    xorl(R(RAX), R(RAX));
    jmp(ld);
    label(llo);
    mov_imm(canon_const((uint64_t)fi.imin, to));
    jmp(ld);
    label(lhi);
    mov_imm(canon_const((uint64_t)fi.imax, to));
    label(ld);
}

static void gen_int_to_float(Type *from, Type *to) {
    bool f = is_f32(to);
    Type *ft = conc(from);
    if (ft->kind == TYPE_UINT64 || ft->kind == TYPE_USIZE) {
        int lbig = new_label(), ld = new_label();
        testq(R(RAX), R(RAX));
        jcc(CC_S, lbig);
        (f ? cvtsi2ssq(R(RAX), X(0)) : cvtsi2sdq(R(RAX), X(0)));
        jmp(ld);
        label(lbig);
        movq(R(RAX), R(RCX));
        shrq(IMM(1), R(RCX));
        andl(IMM(1), R(RAX));
        orq(R(RAX), R(RCX));
        (f ? cvtsi2ssq(R(RCX), X(0)) : cvtsi2sdq(R(RCX), X(0)));
        (f ? addss(X(0), X(0)) : addsd(X(0), X(0)));
        label(ld);
        return;
    }
    (f ? cvtsi2ssq(R(RAX), X(0)) : cvtsi2sdq(R(RAX), X(0)));
}

static void gen_checked_narrow(Type *from, Type *to, SrcLoc loc) {
    from = conc(type_enum_underlying(conc(from)));
    to = conc(to);
    int64_t tmin, tmax; double fv; bool isf;
    type_prop_value(to, "min", &tmin, &fv, &isf);
    type_prop_value(to, "max", &tmax, &fv, &isf);
    bool to_u64 = (to->kind == TYPE_UINT64 || to->kind == TYPE_USIZE);
    if (!int_signed(from)) {
        if (!to_u64) {
            mov_imm_reg(tmax, R(RDX));
            cmpq(R(RDX), R(RAX));
            overflow_fail_jump(loc, "cast", CC_A);
        }
    } else if (to_u64) {
        testq(R(RAX), R(RAX));
        overflow_fail_jump(loc, "cast", CC_S);
    } else {
        mov_imm_reg(tmin, R(RDX));
        cmpq(R(RDX), R(RAX));
        overflow_fail_jump(loc, "cast", CC_L);
        mov_imm_reg(tmax, R(RDX));
        cmpq(R(RDX), R(RAX));
        overflow_fail_jump(loc, "cast", CC_G);
    }
    normalize(to);
}

static void gen_cast(Expr *e) {
    Expr *op = e->cast.operand;
    Type *from = conc(op->type), *to = conc(e->cast.target);
    if (to->kind == TYPE_C_FUNC && fn_static_target(op)) {
        gen_c_fn_pointer(op);
        return;
    }
    if (is_cstr_type(from) && is_str_type(to)) {
        gen_expr(op);
        int32_t t = slot_alloc(16, 8);
        movq(R(RAX), fp(t));
        movq(R(RAX), R(RDI));
        call_c("strlen");
        len_cap(e->loc);
        movq(R(RAX), fp(t + 8));
        leaq(fp(t), R(RAX));
        return;
    }
    ValKind fk = val_kind(from), tk = val_kind(to);
    if (fk == VK_FLOAT && tk == VK_INT) {
        gen_expr(op);
        bool sat = !(g_guards_suppressed && facts_guard_governs(e, subst_resolve));
        gen_float_to_int(from, to, sat);
        return;
    }
    gen_expr(op);
    if (fk == VK_INT && tk == VK_INT) {
        if (g_overflow_checked && facts_overflow_governs(e, subst_resolve))
            gen_checked_narrow(from, to, e->loc);
        else
            normalize(to);
        return;
    }
    if (fk == VK_INT && tk == VK_FLOAT) { gen_int_to_float(from, to); return; }
    if (fk == VK_FLOAT && tk == VK_FLOAT) {
        if (is_f32(from) && !is_f32(to)) cvtss2sd(X(0), X(0));
        else if (!is_f32(from) && is_f32(to)) cvtsd2ss(X(0), X(0));
        return;
    }
    /* Aggregate-to-aggregate casts only move const: the bits are the same. */
}

/* ================================================================
 * Literals and constructors
 * ================================================================ */

/* Check that the value in %rax (canonical, of the field's type) fits bit
 * field `x`; fails as the C runtime's fc_bits_fit does. */
static void bits_guard(ExtField *x, const char *field, SrcLoc loc) {
    int w = (int)x->bit_width;
    char *rest = str_sprintf(x->csigned ? "value %%lld does not fit the %d-bit field '%s'\n"
                                        : "value %%llu does not fit the %d-bit field '%s'\n",
                             w, field);
    int m = msg_label(loc, rest);
    free(rest);
    int l = fail_begin();
    movq(R(RAX), R(RDX));
    fail_end(m);
    if (x->csigned) {
        int64_t hi = ((int64_t)1 << (w - 1)) - 1;
        mov_imm_reg(hi, R(RCX));
        cmpq(R(RCX), R(RAX));
        jcc(CC_G, l);
        mov_imm_reg(-hi - 1, R(RCX));
        cmpq(R(RCX), R(RAX));
        jcc(CC_L, l);
    } else {
        mov_imm_reg((int64_t)(((uint64_t)1 << w) - 1), R(RCX));
        cmpq(R(RCX), R(RAX));
        jcc(CC_A, l);
    }
}

/* Whether a store of `value` into bit field `name` of `st` is checked here. */
static bool bits_checked_here(Type *st, const char *name, Expr *value, Expr *governed) {
    return facts_bits_store_checked(facts_bits_field(st, name), value) &&
           !(g_guards_suppressed && facts_guard_governs(governed, subst_resolve));
}

/* A bit-layout struct literal: each field's bits stored into a zeroed slot in
 * written order, then the integer loaded. */
static void gen_bits_lit(Expr *e, Type *st) {
    int32_t t = slot_alloc(8, 8);
    movq(IMM(0), fp(t));
    for (int i = 0; i < e->struct_lit.field_count; i++) {
        int64_t off; Type *ft; ExtField *x;
        const char *name = e->struct_lit.fields[i].name;
        if (!field_info_x(st, name, &off, &ft, &x) || !x) {
            internal_error(e->loc, "no bit field '%s'", name);
            continue;
        }
        Expr *v = e->struct_lit.fields[i].value;
        gen_expr(v);
        if (bits_checked_here(st, name, v, e)) bits_guard(x, name, v->loc);
        store_ext_field(x, RBP, t, t);
    }
    load_int(st, fp(t));
}

/* A store into a bit field: the containing integer is read, the field's bits
 * replaced, and the integer written back (see the C backend's
 * emit_bits_store). The target's place is found before the value. */
static void gen_bits_store(Expr *e, Type *st) {
    Expr *target = e->assign.target, *obj = target->field.object;
    const char *name = target->field.name;
    int64_t off; Type *ft; ExtField *x;
    if (!field_info_x(st, name, &off, &ft, &x) || !x) {
        internal_error(e->loc, "no bit field '%s'", name);
        return;
    }
    bool check = bits_checked_here(st, name, e->assign.value, e);
    Opnd m;
    Type *mt;
    if (target->kind == EXPR_FIELD && fixed_place(obj, &m, &mt) &&
        (m.kind == OPND_REG || (m.kind == OPND_MEM && (m.base == RBP || m.base == RIP)))) {
        gen_expr(e->assign.value);
        if (check) bits_guard(x, name, e->assign.value->loc);
        int up = 64 - (int)x->bit_width;
        movq(R(RAX), R(RCX));
        if (up > 0) { shlq(IMM(up), R(RCX)); shrq(IMM(up), R(RCX)); }
        if (x->bit_off) shlq(IMM(x->bit_off), R(RCX));
        load_int_to(st, m, R11);
        uint64_t mask = (x->bit_width >= 64 ? ~0ULL : ((1ULL << x->bit_width) - 1)) << x->bit_off;
        movabsq((int64_t)~mask, R(RDI));
        andq(R(RDI), R(R11));
        orq(R(RCX), R(R11));
        movq(R(R11), R(RAX));
        normalize(st);
        store_at(st, m);
        return;
    }
    if (target->kind == EXPR_FIELD) gen_addr(obj);
    else gen_expr(obj);                 /* the pointer */
    int32_t s = spill_push();
    movq(R(RAX), fp(s));
    gen_expr(e->assign.value);
    if (check) bits_guard(x, name, e->assign.value->loc);
    movq(fp(s), R(RDX));
    spill_pop();
    store_ext_field(x, RDX, 0, 0);
}

static void gen_struct_lit(Expr *e) {
    Type *st = conc(e->type);
    if (st->struc.bits_repr) { gen_bits_lit(e, st); return; }
    Layout *L = agg_layout(st);
    int32_t t = temp_alloc(st);
    bool fixed = false;
    for (int i = 0; i < L->n; i++)
        if (conc(L->ftype[i])->kind == TYPE_FIXED_ARRAY) fixed = true;
    if (fixed || e->struct_lit.field_count < L->n) zero_mem(RBP, t, L->size);
    for (int i = 0; i < e->struct_lit.field_count; i++) {
        int64_t off; Type *ft; ExtField *x;
        if (!field_info_x(st, e->struct_lit.fields[i].name, &off, &ft, &x)) {
            internal_error(e->loc, "no field '%s'", e->struct_lit.fields[i].name);
            continue;
        }
        if (x) {
            gen_expr(e->struct_lit.fields[i].value);
            store_ext_field(x, RBP, t, t + off);
            continue;
        }
        Expr *v = e->struct_lit.fields[i].value;
        Type *cft = conc(ft);
        if (cft->kind == TYPE_FIXED_ARRAY) {
            int64_t cap = fixarr_size(cft), es = ty_size(cft->fixed_array.elem);
            gen_expr(v);
            char *rest = str_sprintf("fixed-array field '%s' overflow: len=%%lld capacity=%lld\n",
                                     e->struct_lit.fields[i].name, (long long)cap);
            int m = msg_label(v->loc, rest);
            free(rest);
            int l = fail_begin();
            fail_end(m);
            load_len_to(M(RAX, 8), RDX);
            cmpq(IMM(cap), R(RDX));
            jcc(CC_G, l);
            movq(M(RAX, 0), R(RSI));
            leaq(fp(t + (int32_t)off), R(RDI));
            if (es != 1) imulq3(es, R(RDX), R(RCX));
            else movq(R(RDX), R(RCX));
            rep_movsb();
            continue;
        }
        gen_expr(v);
        store_val(ft, RBP, t + off);
    }
    leaq(fp(t), R(RAX));
}

static void gen_tuple_lit(Expr *e) {
    Type *tt = conc(e->type);
    Layout *L = agg_layout(tt);
    int32_t t = temp_alloc(tt);
    for (int i = 0; i < e->tuple_lit.elem_count && i < L->n; i++) {
        gen_expr(e->tuple_lit.elems[i]);
        store_val(L->ftype[i], RBP, t + L->off[i]);
    }
    leaq(fp(t), R(RAX));
}

/* Allocate `size_reg`-many bytes (in %rax) on the stack; the address lands
 * in %rax. */
static void dyn_alloca_rax(void) {
    addq(IMM(15), R(RAX));
    andq(IMM(-16), R(RAX));
    subq(R(RAX), R(RSP));
    movq(R(RSP), R(RAX));
}

/* As dyn_alloca_rax, with the memory zeroed. */
static void dyn_alloca_zeroed_rax(void) {
    int32_t bytes = slot_alloc(8, 8);
    int32_t mem = slot_alloc(8, 8);
    movq(R(RAX), fp(bytes));
    dyn_alloca_rax();
    movq(R(RAX), fp(mem));
    movq(R(RAX), R(RDI));
    movq(fp(bytes), R(RCX));
    xorl(R(RAX), R(RAX));
    rep_stosb();
    movq(fp(mem), R(RAX));
}

static int static_literal_label(Expr *e, bool *build);

/* `const T[] {...}`: a slice over static read-only data. Elements only the C
 * compiler knows (an extern constant) are stored into static memory each time
 * the literal is reached; they are constants, so each time the same. */
static void gen_const_array_lit(Expr *e) {
    Type *elem = conc(e->array_lit.elem_type);
    int64_t N = literal_len(e), es = ty_size(elem);
    int32_t hdr = slot_alloc(16, 8);
    if (N == 0) {
        zero_mem(RBP, hdr, 16);
        leaq(fp(hdr), R(RAX));
        return;
    }
    bool build;
    int l = static_literal_label(e, &build);
    for (int i = 0; build && i < e->array_lit.elem_count; i++) {
        gen_expr(e->array_lit.elems[i]);
        leaq(RIPREL(l, 0), R(RDX));
        store_val(elem, RDX, i * es);
    }
    leaq(RIPREL(l, 0), R(RAX));
    movq(R(RAX), fp(hdr));
    movq(IMM(N), fp(hdr + 8));
    leaq(fp(hdr), R(RAX));
}

/* T[] {...}: a slice over a frame slot (fixed size), or over fresh stack
 * memory each evaluation (`dynamic`, the alloca form). */
static void gen_array_lit(Expr *e, bool dynamic) {
    if (e->array_lit.is_const) { gen_const_array_lit(e); return; }
    Type *elem = conc(e->array_lit.elem_type);
    int64_t es = ty_size(elem);
    Expr *se = e->array_lit.size_expr;
    bool const_n = se && se->kind == EXPR_INT_LIT;
    int64_t N = const_n ? (int64_t)se->int_lit.value : 0;
    int32_t hdr = slot_alloc(16, 8);
    int32_t nslot = 0;
    if (!const_n) {
        gen_expr(se);
        nslot = slot_alloc(8, 8);
        movq(R(RAX), fp(nslot));
    }
    bool on_frame = const_n && !dynamic && N > 0;
    int32_t back = 0;
    if (on_frame) {
        back = slot_alloc(align_up(N * es, 8), ty_align(elem) > 8 ? ty_align(elem) : 8);
        leaq(fp(back), R(RAX));
    } else if (const_n) {
        mov_imm(N * es);
        dyn_alloca_rax();
    } else {
        movq(fp(nslot), R(RAX));
        scale_reg(es, RAX);
        dyn_alloca_rax();
    }
    movq(R(RAX), fp(hdr));
    if (const_n) movq(IMM(N), fp(hdr + 8));
    else { movq(fp(nslot), R(RCX)); movq(R(RCX), fp(hdr + 8)); }
    if (e->array_lit.elem_count == 0) {
        if (on_frame) zero_mem(RBP, back, N * es);
        else {
            movq(fp(hdr), R(RDI));
            load_len_to(fp(hdr + 8), RCX);
            scale_reg(es, RCX);
            xorl(R(RAX), R(RAX));
            rep_stosb();
        }
    } else {
        for (int i = 0; i < e->array_lit.elem_count; i++) {
            gen_expr(e->array_lit.elems[i]);
            if (on_frame) store_val(elem, RBP, back + i * es);
            else {
                movq(fp(hdr), R(RDX));
                store_val(elem, RDX, i * es);
            }
        }
    }
    leaq(fp(hdr), R(RAX));
}

static void gen_slice_lit(Expr *e) {
    int32_t t = slot_alloc(16, 8);
    /* ptr and len in their written order; the checks follow both */
    if (e->slice_lit.len_first) {
        gen_expr(e->slice_lit.len_expr);
        movq(R(RAX), fp(t + 8));
        gen_expr(e->slice_lit.ptr_expr);
        movq(R(RAX), fp(t));
        movq(fp(t + 8), R(RAX));
    } else {
        gen_expr(e->slice_lit.ptr_expr);
        movq(R(RAX), fp(t));
        gen_expr(e->slice_lit.len_expr);
    }
    if (!e->slice_lit.len_nonneg) len_nonneg(e->loc);
    /* pass2 judges a literal len against the capacity */
    Expr *le = e->slice_lit.len_expr;
    if (le->kind == EXPR_CAST) le = le->cast.operand;
    if (le->kind != EXPR_INT_LIT) len_cap(e->loc);
    movq(R(RAX), fp(t + 8));
    leaq(fp(t), R(RAX));
}

static void gen_some(Expr *e) {
    Type *ot = conc(e->type);
    if (is_null_sentinel(ot)) {
        gen_expr(e->some_expr.value);
        if (!ptr_value_provably_nonnull(e->some_expr.value)) {
            int l = fail_simple(e->loc, "some() of a null pointer (pointer options use null as the none sentinel)\n");
            testq(R(RAX), R(RAX));
            jcc(CC_E, l);
        }
        return;
    }
    int32_t t = temp_alloc(ot);
    Type *in = conc(ot->option.inner);
    int64_t is = ty_size(in);
    zero_mem(RBP, t, ty_size(ot));
    gen_expr(e->some_expr.value);
    store_val(in, RBP, t);
    movb(IMM(1), fp(t + (int32_t)is));
    leaq(fp(t), R(RAX));
}

static void gen_ok(Expr *e) {
    Type *rt = conc(e->type);
    int32_t t = temp_alloc(rt);
    if (e->ok_expr.value) {
        gen_expr(e->ok_expr.value);
        store_val(rt->result.inner, RBP, t);
    }
    /* The whole word when the code has one to itself: a copy reads it as one, and
     * would wait for a narrower store. */
    int32_t code = result_err_off(rt);
    if (code % 8 == 0 && ty_size(rt) == code + 8) movq(IMM(0), fp(t + code));
    else movl(IMM(0), fp(t + code));
    leaq(fp(t), R(RAX));
}

static void gen_err(Expr *e) {
    Type *rt = conc(e->type);
    int32_t t = temp_alloc(rt);
    gen_expr(e->err_expr.code);
    if (!int_value_provably_nonzero(e->err_expr.code)) {
        int l = fail_simple(e->loc, "err() with code 0 (0 is the ok tag; error codes must be non-zero)\n");
        testl(R(RAX), R(RAX));
        jcc(CC_E, l);
    }
    int32_t cs = spill_push();
    movq(R(RAX), fp(cs));
    zero_mem(RBP, t, ty_size(rt));
    movq(fp(cs), R(RAX));
    spill_pop();
    movl(R(RAX), fp(t + result_err_off(rt)));
    leaq(fp(t), R(RAX));
}

static void gen_default(Type *t) {
    switch (val_kind(t)) {
    case VK_INT: xorl(R(RAX), R(RAX)); return;
    case VK_FLOAT: xorps(X(0), X(0)); return;
    case VK_VOID: return;
    case VK_AGG: {
        int32_t s = temp_alloc(t);
        zero_mem(RBP, s, ty_size(t));
        leaq(fp(s), R(RAX));
        return;
    }
    }
}

/* The layout of a capturing lambda's context: each capture's offset. */
static int64_t ctx_layout(Expr *lam, int64_t *offs, int64_t *align_out) {
    int64_t cur = 0, maxa = 1;
    for (int i = 0; i < lam->func.capture_count; i++) {
        int64_t s, a;
        ty_layout(lam->func.captures[i].type, &s, &a);
        cur = align_up(cur, a);
        if (offs) offs[i] = cur;
        cur += s;
        if (a > maxa) maxa = a;
    }
    if (align_out) *align_out = maxa;
    return align_up(cur, maxa);
}

/* Store each capture's current value into the context at (%rdx base +
 * offset) or a frame slot. */
static void fill_captures(Expr *lam, Reg base, int64_t base_off) {
    int n = lam->func.capture_count;
    int64_t *offs = xcalloc((size_t)(n ? n : 1), sizeof(int64_t));
    ctx_layout(lam, offs, NULL);
    for (int i = 0; i < n; i++) {
        Capture *c = &lam->func.captures[i];
        Opnd home;
        if (!local_find(c->codegen_name, &home)) {
            internal_error(lam->loc, "capture '%s' not in scope", c->name);
            continue;
        }
        if (c->take_address) {
            /* A `let mut` captured by reference: its address (the register
             * allocator kept it in memory, see ra_node). */
            if (home.kind != OPND_MEM) {
                internal_error(lam->loc, "by-reference capture '%s' in a register", c->name);
                continue;
            }
            leaq(home, R(RAX));
        } else {
            load_val(c->type, home);
        }
        if (base != RBP) {
            /* the base pointer lives in a spill slot passed as base_off */
            movq(fp((int32_t)base_off), R(RDX));
            store_val(c->type, RDX, offs[i]);
        } else {
            store_val(c->type, RBP, base_off + offs[i]);
        }
    }
    free(offs);
}

static void gen_func_value(Expr *e) {
    const char *sym = lambda_c_name(e);
    if (e->func.capture_count == 0) {
        leaq(RIPREL(fnval_label(sym), 0), R(RAX));
        return;
    }
    int64_t al;
    int64_t size = ctx_layout(e, NULL, &al);
    int32_t ctx = slot_alloc(align_up(size, 8), al > 8 ? al : 8);
    fill_captures(e, RBP, ctx);
    int32_t fv = slot_alloc(16, 8);
    leaq(RIPREL(asm_sym(sym), 0), R(RAX));
    movq(R(RAX), fp(fv));
    leaq(fp(ctx), R(RAX));
    movq(R(RAX), fp(fv + 8));
    leaq(fp(fv), R(RAX));
}

/* ================================================================
 * Allocation
 * ================================================================ */

/* %rdi = max(%rax, 1): an element count for a heap request that may be 0. */
static void alloc_n_rdi(void) {
    movq(R(RAX), R(RDI));
    testq(R(RDI), R(RDI));
    movl(IMM(1), R(RCX));
    cmovq(CC_LE, R(RCX), R(RDI));
}

/* Build an option over a slice from %rax (pointer, NULL on failure) and the
 * length in `len_slot`; leaves the option's address in %rax. */
static void some_slice_or_none(Type *opt, int32_t len_slot) {
    int32_t t = temp_alloc(opt);
    zero_mem(RBP, t, ty_size(opt));     /* small: does not touch %rax */
    int lnone = new_label();
    testq(R(RAX), R(RAX));
    jcc(CC_E, lnone);
    movq(R(RAX), fp(t));
    movq(fp(len_slot), R(RCX));
    movq(R(RCX), fp(t + 8));
    movb(IMM(1), fp(t + 16));
    label(lnone);
    leaq(fp(t), R(RAX));
}

/* %rax = the element count of an alloc or alloca, failing when it is
 * negative. Returns what else can be wrong with it. */
static CountRisk gen_alloc_count(Expr *e) {
    CountRisk risk = alloc_count_risk(e->alloc_expr.size_expr);
    gen_expr(e->alloc_expr.size_expr);
    if (risk == COUNT_SIGNED) len_nonneg(e->loc);
    return risk;
}

/* %rax = the bytes of an alloca of %rax elements of `es` bytes each, failing
 * when that is more than any object has, as the emitted C's fc_alloca_size
 * does. */
static void alloca_size_rax(int64_t es, SrcLoc loc) {
    int m = msg_label(loc, "alloca is too large: count=%llu, element size=%llu\n");
    int l = fail_begin();
    movq(R(RAX), R(RDX));
    movq(IMM(es), R(RCX));
    fail_end(m);
    movq(IMM(INT64_MAX / es), R(RCX));
    cmpq(R(RCX), R(RAX));
    jcc(CC_A, l);
    scale_reg(es, RAX);
}

/* %rax = memory from calloc(%rdi, %rsi), or with `zeroed` false malloc(%rdi),
 * or NULL. `al` is the frame slot that holds the allocator to ask instead, 0
 * for the heap, and `align` what the memory is for. */
static void heap_call(bool zeroed, int32_t al, int64_t align) {
    if (!al) { call_c(zeroed ? "calloc" : "malloc"); return; }
    if (g_hold_n) internal_error((SrcLoc){0}, "an allocator called while a value is held in a register");
    if (zeroed) movq(R(RSI), R(RDX));
    else movl(IMM(1), R(RDX));
    movq(R(RDI), R(RSI));
    leaq(fp(al), R(RDI));
    movq(IMM(align), R(RCX));
    movl(IMM(zeroed ? 1 : 0), R(R8));
    movl(IMM(0), R(R9));
    call_sym(ALLOCATOR_TAKE);
}

/* The frame slot holding the allocator `operand` names, 0 for the heap. */
static int32_t gen_allocator(Expr *operand) {
    Expr *mem = custom_allocator(operand);
    if (!mem) return 0;
    gen_expr(mem);
    int32_t al = slot_alloc(16, 8);
    copy_mem(RBP, al, RAX, 0, 16);
    return al;
}

static void gen_alloc(Expr *e) {
    int32_t al = gen_allocator(e->alloc_expr.allocator);
    Expr *init = e->alloc_expr.init_expr;
    Type *at = e->alloc_expr.alloc_type ? conc(e->alloc_expr.alloc_type) : NULL;
    if (e->alloc_expr.is_stack) {
        if (at && e->alloc_expr.size_expr && e->alloc_expr.alloc_raw) {
            gen_alloc_count(e);
            alloca_size_rax(ty_size(at), e->loc);
            dyn_alloca_zeroed_rax();
        } else if (at && e->alloc_expr.size_expr) {
            gen_alloc_count(e);
            len_cap(e->loc);
            int32_t t = slot_alloc(16, 8);
            movq(R(RAX), fp(t + 8));
            alloca_size_rax(ty_size(at), e->loc);
            dyn_alloca_zeroed_rax();
            movq(R(RAX), fp(t));
            leaq(fp(t), R(RAX));
        } else if (init && init->kind == EXPR_INTERP_STRING) {
            gen_interp(init, NULL, 0);
        } else if (init && init->kind == EXPR_ARRAY_LIT) {
            gen_array_lit(init, true);
        } else {
            gen_expr(init);
        }
        return;
    }
    if (at && e->alloc_expr.size_expr && e->alloc_expr.alloc_raw) {
        /* A count past the largest i64 is an allocation that cannot succeed:
         * none, a null pointer. */
        int lnone = -1;
        if (gen_alloc_count(e) == COUNT_UNSIGNED) {
            lnone = new_label();
            testq(R(RAX), R(RAX));
            movl(IMM(0), R(RCX));
            cmovq(CC_S, R(RCX), R(RAX));
            jcc(CC_S, lnone);
        }
        alloc_n_rdi();
        movq(IMM(ty_size(at)), R(RSI));
        heap_call(true, al, ty_align(at));
        if (lnone >= 0) label(lnone);
        return;
    }
    if (at && e->alloc_expr.size_expr) {
        CountRisk risk = gen_alloc_count(e);
        int32_t ls = slot_alloc(8, 8);
        movq(R(RAX), fp(ls));
        /* A count over the stored width (a narrow --len-repr, or past the
         * largest i64) is an allocation that cannot succeed: none, not a
         * trap. */
        int lnone = -1;
        if (g_len_repr < 64 || risk == COUNT_UNSIGNED) {
            lnone = new_label();
            movq(IMM(fc_len_max()), R(RCX));
            cmpq(R(RCX), R(RAX));
            movl(IMM(0), R(RAX));
            jcc(CC_A, lnone);
            movq(fp(ls), R(RAX));
        }
        alloc_n_rdi();
        movq(IMM(ty_size(at)), R(RSI));
        heap_call(true, al, ty_align(at));
        if (lnone >= 0) label(lnone);
        some_slice_or_none(conc(e->type), ls);
        return;
    }
    if (at) {
        movl(IMM(1), R(RDI));
        movq(IMM(ty_size(at)), R(RSI));
        heap_call(true, al, ty_align(at));
        return;
    }
    if (init->kind == EXPR_STRING_LIT) {
        int n;
        unsigned char *b = decode_lit(init->string_lit.value, init->string_lit.length, &n);
        int sl = str_label(b, n);
        free(b);
        int32_t ls = slot_alloc(8, 8);
        movq(IMM(n), fp(ls));
        movl(IMM(n > 0 ? n : 1), R(RDI));
        heap_call(false, al, 1);
        int lnull = new_label();
        testq(R(RAX), R(RAX));
        jcc(CC_E, lnull);
        movq(R(RAX), R(RDI));
        leaq(RIPREL(sl, 0), R(RSI));
        movl(IMM(n), R(RDX));
        call_c("memcpy");
        label(lnull);
        some_slice_or_none(conc(e->type), ls);
        return;
    }
    if (init->kind == EXPR_CSTRING_LIT) {
        int n;
        unsigned char *b = decode_lit(init->cstring_lit.value, init->cstring_lit.length, &n);
        int sl = str_label(b, n);
        free(b);
        movl(IMM(n + 1), R(RDI));
        heap_call(false, al, 1);
        int lnull = new_label();
        testq(R(RAX), R(RAX));
        jcc(CC_E, lnull);
        movq(R(RAX), R(RDI));
        leaq(RIPREL(sl, 0), R(RSI));
        movl(IMM(n + 1), R(RDX));
        call_c("memcpy");
        label(lnull);
        return;
    }
    if (init->kind == EXPR_INTERP_STRING) { gen_interp(init, conc(e->type), al); return; }
    if (init->kind == EXPR_ARRAY_LIT) {
        Type *elem = conc(init->array_lit.elem_type);
        int64_t es = ty_size(elem);
        int64_t N = init->array_lit.size_expr->int_lit.value;
        int ec = init->array_lit.elem_count;
        int32_t ls = slot_alloc(8, 8);
        movq(IMM(N), fp(ls));
        if (ec == 0) {
            movq(IMM((N > 0 ? N : 1)), R(RDI));
            movq(IMM(es), R(RSI));
            heap_call(true, al, ty_align(elem));
        } else {
            movq(IMM((N * es > 0 ? N * es : 1)), R(RDI));
            heap_call(false, al, ty_align(elem));
        }
        int32_t p = slot_alloc(8, 8);
        movq(R(RAX), fp(p));
        int lnull = new_label();
        testq(R(RAX), R(RAX));
        jcc(CC_E, lnull);
        for (int i = 0; i < ec; i++) {
            gen_expr(init->array_lit.elems[i]);
            movq(fp(p), R(RDX));
            store_val(elem, RDX, i * es);
        }
        label(lnull);
        movq(fp(p), R(RAX));
        some_slice_or_none(conc(e->type), ls);
        return;
    }
    /* alloc(lambda) builds the context on the heap; alloc_copy(f) copies f's. */
    if (init->kind == EXPR_FUNC || e->alloc_expr.closure_src) {
        bool literal = init->kind == EXPR_FUNC;
        Expr *lam = literal ? init : e->alloc_expr.closure_src;
        int64_t ctx_align;
        int64_t size = ctx_layout(lam, NULL, &ctx_align);
        Type *opt = conc(e->type);
        int32_t src = 0;
        if (!literal) {
            gen_expr(init);
            src = slot_alloc(16, 8);
            copy_mem(RBP, src, RAX, 0, 16);
        }
        movq(IMM((size > 0 ? size : 1)), R(RDI));
        heap_call(false, al, ctx_align);
        int32_t p = slot_alloc(8, 8);
        movq(R(RAX), fp(p));
        int32_t t = temp_alloc(opt);
        zero_mem(RBP, t, ty_size(opt));
        int lnull = new_label();
        movq(fp(p), R(RAX));
        testq(R(RAX), R(RAX));
        jcc(CC_E, lnull);
        if (literal) {
            fill_captures(lam, RDX, p);
            leaq(RIPREL(asm_sym(lambda_c_name(lam)), 0), R(RAX));
        } else {
            movq(fp(p), R(RDI));
            movq(fp(src + 8), R(RSI));
            movq(IMM(size), R(RDX));
            call_c("memcpy");
            movq(fp(src), R(RAX));
        }
        movq(R(RAX), fp(t));
        movq(fp(p), R(RAX));
        movq(R(RAX), fp(t + 8));
        movb(IMM(1), fp(t + 16));
        label(lnull);
        leaq(fp(t), R(RAX));
        return;
    }
    Type *it = conc(init->type);
    /* alloc of a struct, tuple or union literal, and alloc_copy of any value
     * but a slice, string or closure: the value stored into a new heap object. */
    if (e->alloc_expr.box) {
        int64_t sz = ty_size(it);
        movq(IMM((sz > 0 ? sz : 1)), R(RDI));
        heap_call(false, al, ty_align(it));
        int32_t p = slot_alloc(8, 8);
        movq(R(RAX), fp(p));
        int lnull = new_label();
        testq(R(RAX), R(RAX));
        jcc(CC_E, lnull);
        gen_expr(init);
        movq(fp(p), R(RDX));
        store_val(it, RDX, 0);
        label(lnull);
        movq(fp(p), R(RAX));
        return;
    }
    /* alloc_copy(slice): the elements copied to the heap. */
    if (it->kind == TYPE_SLICE) {
        int64_t es = ty_size(it->slice.elem);
        gen_expr(init);
        int32_t s = slot_alloc(16, 8);
        copy_mem(RBP, s, RAX, 0, 16);
        load_len_to(fp(s + 8), RAX);
        alloc_n_rdi();
        scale_reg(es, RDI);
        heap_call(false, al, ty_align(it->slice.elem));
        int lnull = new_label();
        int32_t p = slot_alloc(8, 8);
        movq(R(RAX), fp(p));
        testq(R(RAX), R(RAX));
        jcc(CC_E, lnull);
        movq(R(RAX), R(RDI));
        movq(fp(s), R(RSI));
        load_len_to(fp(s + 8), RDX);
        scale_reg(es, RDX);
        call_c("memcpy");
        label(lnull);
        movq(fp(p), R(RAX));
        some_slice_or_none(conc(e->type), s + 8);
        return;
    }
    internal_error(e->loc, "alloc form not supported");
}

static void gen_free(Expr *e) {
    Type *ot = conc(e->free_expr.operand->type);
    gen_expr(e->free_expr.operand);
    if (ot->kind == TYPE_SLICE) movq(M(RAX, 0), R(RDI));
    else if (ot->kind == TYPE_FUNC) movq(M(RAX, 8), R(RDI));
    else movq(R(RAX), R(RDI));
    if (custom_allocator(e->free_expr.allocator)) {
        int32_t p = slot_alloc(8, 8);
        movq(R(RDI), fp(p));
        int32_t al = gen_allocator(e->free_expr.allocator);
        if (g_hold_n) internal_error(e->loc, "an allocator called while a value is held in a register");
        leaq(fp(al), R(RDI));
        movq(fp(p), R(RSI));
        movl(IMM(0), R(RDX));
        call_sym(ALLOCATOR_GIVE);
        return;
    }
    call_c("free");
}

/* ================================================================
 * String interpolation (memcpy and snprintf, as the emitted C does)
 * ================================================================ */

static void fmt_put_byte(Buf *b, unsigned char c) {
    if (c == '%') buf_put(b, "%%", 2);
    else buf_put(b, (const char *)&c, 1);
}

/* `alloc_opt` is the result type under alloc, whose allocator is in the slot `al`
 * (see heap_call); NULL for a stack buffer. */
static void gen_interp(Expr *e, Type *alloc_opt, int32_t al) {
    bool heap = alloc_opt != NULL;
    bool is_cstr = e->interp_string.is_cstr;
    int nseg = e->interp_string.segment_count;
    InterpSegment *segs = e->interp_string.segments;
    int32_t *sslot = xcalloc((size_t)(nseg ? nseg : 1), sizeof(int32_t));
    Type **stype = xcalloc((size_t)(nseg ? nseg : 1), sizeof(Type*));

    /* Each interpolated expression once, in source order. */
    for (int i = 0; i < nseg; i++) {
        if (segs[i].is_literal || segs[i].conversion == 'T') continue;
        Type *t = conc(segs[i].expr->type);
        stype[i] = t;
        gen_expr(segs[i].expr);
        if (val_kind(t) == VK_AGG) {
            sslot[i] = temp_alloc(t);
            copy_mem(RBP, sslot[i], RAX, 0, ty_size(t));
        } else {
            sslot[i] = slot_alloc(8, 8);
            (val_kind(t) == VK_FLOAT ? movq(X(0), fp(sslot[i])) : movq(R(RAX), fp(sslot[i])));
        }
    }

    /* c"%.Ns{s}" alone is a plain bounded copy (interp_bounded_copy_prec):
     * min(len, N) bytes and a NUL into a fixed slot, by memcpy rather than
     * snprintf. */
    int copy_prec = heap ? -1 : interp_bounded_copy_prec(e, instance_type);
    if (copy_prec >= 0) {
        int si = 0;
        while (segs[si].is_literal) si++;
        int32_t back = slot_alloc(align_up(copy_prec + 1, 8), 8);
        movq(fp(sslot[si]), R(RSI));
        load_len_to(fp(sslot[si] + 8), RDX);
        int lle = new_label();
        cmpq(IMM(copy_prec), R(RDX));
        jcc(CC_LE, lle);
        movq(IMM(copy_prec), R(RDX));
        label(lle);
        int32_t cn = spill_push();
        movq(R(RDX), fp(cn));
        leaq(fp(back), R(RDI));
        call_c("memcpy");
        movq(fp(cn), R(RCX));
        spill_pop();
        leaq(fp(back), R(RAX));
        movb(IMM(0), MI(RAX, RCX, 1, 0));
        free(sslot);
        free(stype);
        return;
    }

    /* Each string segment's byte count, as the emitted C computes it: a str's
     * length or a cstr's strlen, capped at any written precision. */
    int32_t *snslot = xcalloc((size_t)(nseg ? nseg : 1), sizeof(int32_t));
    for (int i = 0; i < nseg; i++) {
        if (!interp_seg_is_string(&segs[i], stype[i])) continue;
        InterpSpec sp;
        interp_seg_spec(&segs[i], &sp);
        snslot[i] = slot_alloc(8, 8);
        if (is_str_type(stype[i])) {
            load_len_to(fp(sslot[i] + 8), RAX);
        } else {
            movq(fp(sslot[i]), R(RDI));
            call_c("strlen");
        }
        if (sp.precision >= 0) {
            movq(IMM(sp.precision), R(RCX));
            cmpq(R(RCX), R(RAX));
            cmovq(CC_G, R(RCX), R(RAX));
        }
        movq(R(RAX), fp(snslot[i]));
    }

    /* The byte budget. */
    int32_t flen = slot_alloc(8, 8);
    int64_t konst = 0;
    movq(IMM(0), fp(flen));
    for (int i = 0; i < nseg; i++) {
        InterpSegment *seg = &segs[i];
        Type *t = seg->is_literal ? NULL : instance_type(seg->expr->type);
        InterpSegBudget b = interp_seg_budget(seg, t);
        if (!b.runtime) { konst += b.bytes; continue; }
        movq(fp(snslot[i]), R(RAX));
        if (b.bytes > 0) {
            movq(IMM(b.bytes), R(RCX));
            cmpq(R(RCX), R(RAX));
            cmovq(CC_L, R(RCX), R(RAX));
        }
        addq(R(RAX), fp(flen));
    }
    if (konst) addq(IMM(konst), fp(flen));
    /* A str result's len is bounded by the budget: capped once, before the
     * buffer exists. A cstr result has no len. */
    if (g_len_repr < 64 && !is_cstr) {
        movq(fp(flen), R(RAX));
        len_cap(e->loc);
    }

    /* The buffer. */
    int32_t buf = slot_alloc(8, 8);
    int64_t bsize = 0;
    bool fixed = !heap && interp_const_buffer_size(e, instance_type, &bsize) &&
                 !e->interp_string.wrapped;
    if (heap) {
        movq(fp(flen), R(RDI));
        incq(R(RDI));
        heap_call(false, al, 1);
    } else if (fixed) {
        int32_t back = slot_alloc(align_up(bsize + 1, 8), 8);
        leaq(fp(back), R(RAX));
    } else {
        movq(fp(flen), R(RAX));
        incq(R(RAX));
        dyn_alloca_rax();
    }
    movq(R(RAX), fp(buf));

    /* Fill the buffer piece by piece, at offset `fo`, as the emitted C does: a
     * string segment is copied (NULs included) and padded to any field width;
     * the segments between two string segments are one snprintf when they
     * hold a conversion, else a copy of their literal text and %T names. Each
     * piece writes at most its share of the budget. */
    int32_t fo = slot_alloc(8, 8);
    movq(IMM(0), fp(fo));
    int lskip = new_label();
    if (heap) {
        cmpq(IMM(0), fp(buf));
        jcc(CC_E, lskip);
    }
    for (int i = 0; i < nseg; ) {
        if (interp_seg_is_string(&segs[i], stype[i])) {
            InterpSpec sp;
            interp_seg_spec(&segs[i], &sp);
            for (int pass = 0; pass < 2; pass++) {
                if (pass == 1) {
                    movq(fp(buf), R(RDI));
                    movq(fp(fo), R(RCX));
                    addq(R(RCX), R(RDI));
                    movq(fp(sslot[i]), R(RSI));
                    movq(fp(snslot[i]), R(RDX));
                    call_c("memcpy");
                    movq(fp(snslot[i]), R(RAX));
                    addq(R(RAX), fp(fo));
                }
                if (sp.width > 0 && sp.minus == (pass == 1)) {
                    int lnopad = new_label();
                    int32_t pad = slot_alloc(8, 8);
                    movq(IMM(sp.width), R(RDX));
                    movq(fp(snslot[i]), R(RCX));
                    subq(R(RCX), R(RDX));
                    jcc(CC_LE, lnopad);
                    movq(R(RDX), fp(pad));
                    movq(fp(buf), R(RDI));
                    movq(fp(fo), R(RCX));
                    addq(R(RCX), R(RDI));
                    movl(IMM(' '), R(RSI));
                    call_c("memset");
                    movq(fp(pad), R(RAX));
                    addq(R(RAX), fp(fo));
                    label(lnopad);
                }
            }
            i++;
            continue;
        }
        int j = i;
        bool formats = false;
        int64_t share = 0;
        for (; j < nseg; j++) {
            Type *tj = segs[j].is_literal ? NULL : instance_type(segs[j].expr->type);
            if (interp_seg_is_string(&segs[j], tj)) break;
            if (!segs[j].is_literal && segs[j].conversion != 'T') formats = true;
            share += interp_seg_budget(&segs[j], tj).bytes;
        }
        if (share == 0) { i = j; continue; }
        if (!formats) {
            Buf text = { 0 };
            for (int m = i; m < j; m++) {
                if (segs[m].is_literal) {
                    int n;
                    unsigned char *bytes = decode_lit(segs[m].text, segs[m].text_length, &n);
                    buf_put(&text, (const char *)bytes, (size_t)n);
                    free(bytes);
                } else {
                    const char *tn = type_name(instance_type(segs[m].expr->type));
                    buf_put(&text, tn, strlen(tn));
                }
            }
            int tl = str_label((const unsigned char *)(text.p ? text.p : ""), (int)text.len);
            buf_free(&text);
            movq(fp(buf), R(RDI));
            movq(fp(fo), R(RCX));
            addq(R(RCX), R(RDI));
            leaq(RIPREL(tl, 0), R(RSI));
            movq(IMM(share), R(RDX));
            call_c("memcpy");
            addq(IMM(share), fp(fo));
            i = j;
            continue;
        }

        /* One snprintf: the format string and its arguments. */
        Buf fmt = { 0 };
        int acap = 3 + 2 * (j - i) + 64;
        CallArg *args = xcalloc((size_t)acap, sizeof(CallArg));
        int na = 0;
        int32_t at_slot = slot_alloc(8, 8);
        movq(fp(buf), R(RAX));
        movq(fp(fo), R(RCX));
        addq(R(RCX), R(RAX));
        movq(R(RAX), fp(at_slot));
        args[na].type = type_any_ptr(); args[na++].slot = at_slot;
        int32_t size_slot = slot_alloc(8, 8);
        movq(IMM(share + 1), fp(size_slot));
        args[na].type = type_int64(); args[na++].slot = size_slot;
        int32_t fmt_slot = slot_alloc(8, 8);
        args[na].type = type_any_ptr(); args[na++].slot = fmt_slot;
        for (int m = i; m < j; m++) {
            InterpSegment *seg = &segs[m];
            if (seg->is_literal) {
                int n;
                unsigned char *bytes = decode_lit(seg->text, seg->text_length, &n);
                for (int b = 0; b < n; b++) {
                    if (bytes[b] == 0) {
                        buf_puts(&fmt, "%c");
                        if (na >= acap) { acap *= 2; args = xrealloc(args, sizeof(CallArg) * (size_t)acap); }
                        args[na].type = type_int32(); args[na].zero = true; args[na].slot = 0; na++;
                    } else fmt_put_byte(&fmt, bytes[b]);
                }
                free(bytes);
                continue;
            }
            if (seg->conversion == 'T') {
                const char *tn = type_name(instance_type(seg->expr->type));
                for (const char *p = tn; *p; p++) fmt_put_byte(&fmt, (unsigned char)*p);
                continue;
            }
            if (na + 2 >= acap) { acap *= 2; args = xrealloc(args, sizeof(CallArg) * (size_t)acap); }
            Type *t = stype[m];
            char conv = seg->conversion;
            bool int_number = type_is_integer(t) &&
                (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o');
            if (int_number) {
                buf_put(&fmt, "%", 1);
                buf_put(&fmt, seg->text, (size_t)seg->text_length - 1);
                char cc = seg->text[seg->text_length - 1];
                if ((cc == 'd' || cc == 'i') && interp_conv_is_unsigned(cc, t)) cc = 'u';
                buf_printf(&fmt, "ll%c", cc);
            } else {
                buf_put(&fmt, "%", 1);
                buf_put(&fmt, seg->text, (size_t)seg->text_length);
            }
            int32_t as = slot_alloc(8, 8);
            if (val_kind(t) == VK_FLOAT) {
                movq(fp(sslot[m]), X(0));
                if (is_f32(t)) cvtss2sd(X(0), X(0));
                movq(X(0), fp(as));
                args[na].type = type_float64(); args[na++].slot = as;
                continue;
            }
            movq(fp(sslot[m]), R(RAX));
            if (type_is_integer(t) && interp_conv_is_unsigned(conv, t) && int_signed(t)) {
                int w = int_width(t);
                if (w == 1) movzbl(R(RAX), R(RAX));
                else if (w == 2) movzwl(R(RAX), R(RAX));
                else if (w == 4) movl(R(RAX), R(RAX));
            }
            movq(R(RAX), fp(as));
            args[na].type = type_int64(); args[na++].slot = as;
        }
        int fl = str_label((const unsigned char *)(fmt.p ? fmt.p : ""), (int)fmt.len);
        buf_free(&fmt);
        leaq(RIPREL(fl, 0), R(RAX));
        movq(R(RAX), fp(fmt_slot));
        CallSpec cs = { 0 };
        cs.sym = "snprintf";
        cs.plt = true;
        cs.variadic = true;
        cs.ret = type_int32();
        emit_call(&cs, args, na);
        free(args);
        /* A piece advances by what it wrote, at most its share. */
        movslq(R(RAX), R(RAX));
        xorl(R(RCX), R(RCX));
        testq(R(RAX), R(RAX));
        cmovq(CC_S, R(RCX), R(RAX));
        movq(IMM(share), R(RCX));
        cmpq(R(RCX), R(RAX));
        cmovq(CC_G, R(RCX), R(RAX));
        addq(R(RAX), fp(fo));
        i = j;
    }
    movq(fp(buf), R(RAX));
    movq(fp(fo), R(RCX));
    movb(IMM(0), MI(RAX, RCX, 1, 0));
    label(lskip);
    free(sslot);
    free(stype);
    free(snslot);

    if (is_cstr) { movq(fp(buf), R(RAX)); return; }
    if (heap) {
        movq(fp(buf), R(RAX));
        some_slice_or_none(alloc_opt, fo);
        return;
    }
    int32_t t = slot_alloc(16, 8);
    movq(fp(fo), R(RAX));
    movq(R(RAX), fp(t + 8));
    movq(fp(buf), R(RAX));
    movq(R(RAX), fp(t));
    leaq(fp(t), R(RAX));
}

/* ================================================================
 * Assignment
 * ================================================================ */

/* Store a leaf value of type t at (%rax): false, with nothing emitted, if
 * value is not one. */
static bool store_leaf(Type *t, Expr *value) {
    int64_t v;
    int w = int_width(t);
    switch (val_kind(t)) {
    case VK_INT:
        if (int_leaf(value, &v) && (w < 8 || fits_imm32(v))) {
            x_mov(g_cur, w, IMM(v), M(RAX, 0));
            return true;
        }
        Opnd m;
        Type *mt;
        if (fixed_place(value, &m, &mt) && m.kind == OPND_REG) {
            x_mov(g_cur, w, m, M(RAX, 0));
            return true;
        }
        if (!leaf_to(value, RCX)) return false;
        x_mov(g_cur, w, R(RCX), M(RAX, 0));
        return true;
    case VK_FLOAT:
        if (!float_leaf_to(value, 0)) return false;
        store_at(t, M(RAX, 0));
        return true;
    default:
        return false;
    }
}

/* s[i] = v for a slice s whose header is found without code (index_near),
 * an i and a v that make no call, and an int or float element of size 1, 2,
 * 4 or 8: i and its bounds check, then v, then a store through an indexed
 * address. Since v makes no call, nothing it does changes s or i. False,
 * with nothing emitted, for any other assignment. */
static bool store_indexed(Expr *e) {
    Expr *target = e->assign.target, *value = e->assign.value;
    if (target->kind != EXPR_INDEX) return false;
    Type *ot = conc(target->index.object->type);
    if (ot->kind != TYPE_SLICE) return false;
    Type *et = ot->slice.elem;
    int64_t es = ty_size(et);
    ValKind k = val_kind(et);
    if ((k != VK_INT && k != VK_FLOAT) || !sib_scale(es) ||
        !call_free(target->index.index) || !call_free(value))
        return false;
    Expr *obj = target->index.object;
    while (obj->kind == EXPR_GUARD) obj = obj->guard.body;
    if ((obj->kind == EXPR_FIELD || obj->kind == EXPR_DEREF_FIELD) && obj->field.fixed_array_type)
        return false;
    Reg ix;
    Opnd hdr;
    bool unchecked = g_guards_suppressed && facts_guard_governs(target, subst_resolve);
    if (!index_near(target, &ix, &hdr, !unchecked)) return false;
    bool near = hdr.kind == OPND_MEM && hdr.base == RDX;
    Opnd len = hdr;
    len.disp += 8;
    index_check(target, ix, len);
    Opnd h = R(ix);
    bool held = ix == RAX;
    if (held) h = hold_push(value, false);
    int64_t v;
    bool imm = k == VK_INT && int_leaf(value, &v) && (es < 8 || fits_imm32(v));
    if (!imm) gen_expr(value);
    Reg x = h.kind == OPND_REG ? (Reg)h.base : RDX;
    if (h.kind != OPND_REG) movq(h, R(RDX));
    if (near) {     /* the pointer again, which v cannot have changed */
        Opnd pm;
        int64_t off;
        near_slice_field(target->index.object, &pm, &off);
        movq(pm, R(RCX));
        movq(M(RCX, off), R(RCX));
    } else {
        movq(hdr, R(RCX));
    }
    Opnd el = MI(RCX, x, (int)es, 0);
    if (imm) x_mov(g_cur, (int)es, IMM(v), el);
    else store_at(et, el);
    if (held) hold_pop(h);
    return true;
}

static void gen_assign(Expr *e) {
    Expr *target = e->assign.target;
    if ((target->kind == EXPR_FIELD || target->kind == EXPR_DEREF_FIELD) &&
        target->field.fixed_array_type) {
        Type *fat = target->field.fixed_array_type;
        int64_t cap = fixarr_size(fat), es = ty_size(fat->fixed_array.elem);
        gen_addr(target);
        int32_t dst = slot_alloc(8, 8);
        movq(R(RAX), fp(dst));
        gen_expr(e->assign.value);
        int32_t src = slot_alloc(16, 8);
        copy_mem(RBP, src, RAX, 0, 16);
        char *rest = str_sprintf("fixed-array field '%s' overflow: len=%%lld capacity=%lld\n",
                                 target->field.name, (long long)cap);
        int m = msg_label(e->loc, rest);
        free(rest);
        int l = fail_begin();
        fail_end(m);
        load_len_to(fp(src + 8), RDX);
        cmpq(IMM(cap), R(RDX));
        jcc(CC_G, l);
        /* zero the whole field, then copy the source over it */
        movq(fp(dst), R(RDI));
        movq(IMM((cap * es)), R(RCX));
        xorl(R(RAX), R(RAX));
        rep_stosb();
        movq(fp(dst), R(RDI));
        movq(fp(src), R(RSI));
        load_len_to(fp(src + 8), RCX);
        scale_reg(es, RCX);
        rep_movsb();
        return;
    }
    if ((target->kind == EXPR_FIELD && !target->field.codegen_name) || target->kind == EXPR_DEREF_FIELD) {
        Type *st = conc(target->field.object->type);
        if (target->kind == EXPR_DEREF_FIELD) st = conc(st->pointer.pointee);
        if (st->kind == TYPE_STRUCT && st->struc.bits_repr) { gen_bits_store(e, st); return; }
        int64_t off; Type *ft; ExtField *x;
        if (field_info_x(st, target->field.name, &off, &ft, &x) && x) {
            gen_expr(target->field.object);
            int32_t s = spill_push();
            movq(R(RAX), fp(s));
            gen_expr(e->assign.value);
            movq(fp(s), R(RDX));
            spill_pop();
            store_ext_field(x, RDX, 0, off);
            return;
        }
    }
    Opnd m;
    Type *mt;
    /* A place through a register pointer is found before the value is
     * evaluated, so the value must not change the pointer. */
    if (fixed_place(target, &m, &mt) && (val_kind(target->type) != VK_AGG || m.base == RBP) &&
        (m.kind != OPND_MEM || m.base == RBP || m.base == RIP ||
         !(e->assign.value->kind == EXPR_ASSIGN || expr_any_child(e->assign.value, assign_pred, NULL)))) {
        if (m.kind == OPND_REG && leaf_to(e->assign.value, (Reg)m.base)) return;
        if (m.kind == OPND_XMM && float_leaf_to(e->assign.value, m.base)) return;
        gen_expr(e->assign.value);
        store_at(target->type, m);
        return;
    }
    if (store_indexed(e)) return;
    gen_addr(target);
    if (store_leaf(target->type, e->assign.value)) return;
    Opnd h = hold_push(e->assign.value, false);
    gen_expr(e->assign.value);
    Reg base = RDX;
    if (h.kind == OPND_REG) base = (Reg)h.base;
    else movq(h, R(RDX));
    store_val(target->type, base, 0);
    hold_pop(h);
}

/* ================================================================
 * Patterns
 * ================================================================ */

static bool pattern_has_predicate(Pattern *pat) {
    switch (pat->kind) {
    case PAT_WILDCARD: case PAT_BINDING: case PAT_ERROR:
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
            if (!pattern_has_predicate(pat->or_pat.alts[i])) return false;
        return true;
    default:
        return true;
    }
}

static void cmp_rax_imm(int64_t v) {
    if (v >= INT32_MIN && v <= INT32_MAX) cmpq(IMM(v), R(RAX));
    else { mov_imm_reg(v, R(RCX)); cmpq(R(RCX), R(RAX)); }
}

static Type *tuple_elem_type(Pattern *pat, Type *t, int i, int64_t *off) {
    Layout *L = agg_layout(t);
    *off = i < L->n ? L->off[i] : 0;
    return i < L->n ? L->ftype[i] : pat->tuple_pat.resolved_types[i];
}

static void gen_pat_test(Pattern *pat, int32_t off, Type *t, int fail) {
    t = conc(t);
    switch (pat->kind) {
    case PAT_WILDCARD: case PAT_BINDING: case PAT_ERROR: case PAT_CONST_PATH:
        return;
    case PAT_INT_LIT:
        load_int(t, fp(off));
        cmp_rax_imm(canon_const(pat->int_lit.value, t));
        jcc(CC_NE, fail);
        return;
    case PAT_CHAR_LIT:
        load_int(t, fp(off));
        cmp_rax_imm(pat->char_lit.value);
        jcc(CC_NE, fail);
        return;
    case PAT_BOOL_LIT:
        load_int(t, fp(off));
        cmp_rax_imm(pat->bool_lit.value ? 1 : 0);
        jcc(CC_NE, fail);
        return;
    case PAT_STRING_LIT: {
        int n;
        unsigned char *b = decode_lit(pat->string_lit.value, pat->string_lit.length, &n);
        int sl = str_label(b, n);
        free(b);
        if (g_len_repr < 64) {
            load_len_to(fp(off + 8), RAX);
            cmp_rax_imm(n);
        } else cmpq(IMM(n), fp(off + 8));
        jcc(CC_NE, fail);
        if (n > 0) {
            movq(fp(off), R(RDI));
            leaq(RIPREL(sl, 0), R(RSI));
            movl(IMM(n), R(RDX));
            call_c("memcmp");
            testl(R(RAX), R(RAX));
            jcc(CC_NE, fail);
        }
        return;
    }
    case PAT_SOME:
        if (is_null_sentinel(t)) {
            cmpq(IMM(0), fp(off));
            jcc(CC_E, fail);
        } else {
            cmpb(IMM(0), fp(off + (int32_t)ty_size(t->option.inner)));
            jcc(CC_E, fail);
        }
        if (pat->some_pat.inner) gen_pat_test(pat->some_pat.inner, off, t->option.inner, fail);
        return;
    case PAT_NONE:
        if (is_null_sentinel(t)) cmpq(IMM(0), fp(off));
        else cmpb(IMM(0), fp(off + (int32_t)ty_size(t->option.inner)));
        jcc(CC_NE, fail);
        return;
    case PAT_OK:
        cmpl(IMM(0), fp(off + result_err_off(t)));
        jcc(CC_NE, fail);
        if (pat->some_pat.inner) gen_pat_test(pat->some_pat.inner, off, t->result.inner, fail);
        return;
    case PAT_ERR:
        cmpl(IMM(0), fp(off + result_err_off(t)));
        jcc(CC_E, fail);
        if (pat->some_pat.inner)
            gen_pat_test(pat->some_pat.inner, off + result_err_off(t), type_int32(), fail);
        return;
    case PAT_VARIANT:
        if (t->kind == TYPE_ENUM) {
            load_int(t, fp(off));
            cmp_rax_imm(enum_variant_value(t, pat->variant.variant));
            jcc(CC_NE, fail);
            return;
        }
        cmpl(IMM(union_variant_index(t, pat->variant.variant)), fp(off));
        jcc(CC_NE, fail);
        if (pat->variant.payload) {
            Type *pt = union_variant_payload(t, pat->variant.variant);
            if (pt) gen_pat_test(pat->variant.payload, off + (int32_t)agg_layout(t)->payload_off, pt, fail);
        }
        return;
    case PAT_STRUCT:
        for (int i = 0; i < pat->struc.field_count; i++) {
            int64_t fo; Type *ft; ExtField *x;
            if (!field_info_x(t, pat->struc.fields[i].name, &fo, &ft, &x)) continue;
            if (x) {
                if (!pattern_has_predicate(pat->struc.fields[i].pattern)) continue;
                load_ext_field(ft, x, RBP, off, off + fo);
                int32_t v = slot_alloc(8, 8);
                movq(R(RAX), fp(v));
                gen_pat_test(pat->struc.fields[i].pattern, v, ft, fail);
                continue;
            }
            gen_pat_test(pat->struc.fields[i].pattern, off + (int32_t)fo, ft, fail);
        }
        return;
    case PAT_TUPLE:
        for (int i = 0; i < pat->tuple_pat.pattern_count; i++) {
            int64_t fo;
            Type *ft = tuple_elem_type(pat, t, i, &fo);
            gen_pat_test(pat->tuple_pat.patterns[i], off + (int32_t)fo, ft, fail);
        }
        return;
    case PAT_OR: {
        int ok = new_label();
        for (int i = 0; i < pat->or_pat.alt_count; i++) {
            if (!pattern_has_predicate(pat->or_pat.alts[i])) { jmp(ok); break; }
            if (i == pat->or_pat.alt_count - 1) {
                gen_pat_test(pat->or_pat.alts[i], off, t, fail);
            } else {
                int nf = new_label();
                gen_pat_test(pat->or_pat.alts[i], off, t, nf);
                jmp(ok);
                label(nf);
            }
        }
        label(ok);
        return;
    }
    }
}

/* Nonzero while emitting one of the branches that bind a pattern's names: the
 * debug scope of the names then opens where the branches meet. */
static int g_pat_branch;

/* dbg_bind for the names of a match arm's pattern, all of them just stored. */
static void dbg_pat(Pattern *pat, void *unused) {
    if (pat->kind == PAT_BINDING) {
        const char *nm = pat->binding.codegen_name ? pat->binding.codegen_name : pat->binding.name;
        dbg_bind(pat->binding.name, nm, conc(pat->binding.type), pat->loc);
    } else if (pat->kind == PAT_OR) {
        dbg_pat(pat->or_pat.alts[0], unused);   /* the alternatives bind the same names */
    } else {
        pattern_for_each_child(pat, dbg_pat, unused);
    }
}

static void gen_pat_bind(Pattern *pat, int32_t off, Type *t) {
    t = conc(t);
    switch (pat->kind) {
    case PAT_BINDING: {
        const char *nm = pat->binding.codegen_name ? pat->binding.codegen_name : pat->binding.name;
        Opnd home = local_home(nm, t);
        if (val_kind(t) == VK_AGG) copy_mem(RBP, home.disp, RBP, off, ty_size(t));
        else { load_val(t, fp(off)); store_at(t, home); }
        if (!g_pat_branch) dbg_bind(pat->binding.name, nm, t, pat->loc);
        return;
    }
    case PAT_OR: {
        /* The value matches the pattern, so the last alternative needs no test. */
        if (!pattern_binds(pat)) return;
        int done = new_label();
        g_pat_branch++;
        for (int i = 0; i < pat->or_pat.alt_count; i++) {
            Pattern *alt = pat->or_pat.alts[i];
            if (i == pat->or_pat.alt_count - 1 || !pattern_has_predicate(alt)) {
                gen_pat_bind(alt, off, t);
                break;
            }
            int nf = new_label();
            gen_pat_test(alt, off, t, nf);
            gen_pat_bind(alt, off, t);
            jmp(done);
            label(nf);
        }
        g_pat_branch--;
        label(done);
        if (!g_pat_branch) dbg_pat(pat->or_pat.alts[0], NULL);
        return;
    }
    case PAT_SOME:
        if (pat->some_pat.inner) gen_pat_bind(pat->some_pat.inner, off, t->option.inner);
        return;
    case PAT_OK:
        if (pat->some_pat.inner) gen_pat_bind(pat->some_pat.inner, off, t->result.inner);
        return;
    case PAT_ERR:
        if (pat->some_pat.inner)
            gen_pat_bind(pat->some_pat.inner, off + result_err_off(t), type_int32());
        return;
    case PAT_VARIANT:
        if (pat->variant.payload && t->kind == TYPE_UNION) {
            Type *pt = union_variant_payload(t, pat->variant.variant);
            if (pt) gen_pat_bind(pat->variant.payload, off + (int32_t)agg_layout(t)->payload_off, pt);
        }
        return;
    case PAT_STRUCT:
        for (int i = 0; i < pat->struc.field_count; i++) {
            int64_t fo; Type *ft; ExtField *x;
            if (!field_info_x(t, pat->struc.fields[i].name, &fo, &ft, &x)) continue;
            if (x) {
                load_ext_field(ft, x, RBP, off, off + fo);
                int32_t v = slot_alloc(8, 8);
                movq(R(RAX), fp(v));
                gen_pat_bind(pat->struc.fields[i].pattern, v, ft);
                continue;
            }
            gen_pat_bind(pat->struc.fields[i].pattern, off + (int32_t)fo, ft);
        }
        return;
    case PAT_TUPLE:
        for (int i = 0; i < pat->tuple_pat.pattern_count; i++) {
            int64_t fo;
            Type *ft = tuple_elem_type(pat, t, i, &fo);
            gen_pat_bind(pat->tuple_pat.patterns[i], off + (int32_t)fo, ft);
        }
        return;
    default:
        return;
    }
}

/* Put the current value in a frame slot of its own (a match subject, a
 * destructured value): returns the slot. */
static int32_t value_to_slot(Type *t) {
    t = conc(t);
    switch (val_kind(t)) {
    case VK_AGG: {
        int32_t s = temp_alloc(t);
        copy_mem(RBP, s, RAX, 0, ty_size(t));
        return s;
    }
    case VK_FLOAT: { int32_t s = slot_alloc(8, 8); movq(X(0), fp(s)); return s; }
    case VK_INT: { int32_t s = slot_alloc(8, 8); movq(R(RAX), fp(s)); return s; }
    case VK_VOID: return slot_alloc(8, 8);
    }
    return 0;
}

/* ================================================================
 * Control flow
 * ================================================================ */

/* Jump to target when the comparison e is `when`, from the flags it sets,
 * with no bool made of it: false, with nothing emitted, if e is not a
 * comparison of numbers. */
static bool cond_compare(Expr *e, bool when, int target) {
    int op = e->binary.op;
    if (cond_for(op, false) < 0) return false;
    Expr *unw[2];
    binary_widen(e, unw);
    Type *lt = conc(e->binary.left->type);
    bool done = true;
    if (op_calls_eq(op, lt) || op_calls_cmp(op, lt)) {
        done = false;
    } else if (val_kind(lt) == VK_INT) {
        gen_int_compare(e->binary.left, e->binary.right);
        Cond cc = (Cond)cond_for(op, int_signed(lt));
        jcc(when ? cc : (Cond)(cc ^ 1), target);    /* cc ^ 1 is cc's opposite */
    } else if (val_kind(lt) == VK_FLOAT) {
        SseOp uc = is_f32(lt) ? SSE_UCOMISS : SSE_UCOMISD;
        Opnd src = gen_float_operands(e->binary.left, e->binary.right, op == TOK_LT || op == TOK_LTEQ);
        /* Unordered (a NaN) sets ZF, PF and CF: every comparison is false
         * but !=, and only parity tells unordered from equal. */
        if (op == TOK_EQEQ || op == TOK_BANGEQ) {
            sse(uc, src, X(0));
            if ((op == TOK_EQEQ) == when) {
                int skip = new_label();
                jcc(CC_P, skip);
                jcc(CC_E, target);
                label(skip);
            } else {
                jcc(CC_P, target);
                jcc(CC_NE, target);
            }
        } else {
            bool gt = op == TOK_GT || op == TOK_GTEQ;
            (gt ? sse(uc, src, X(0)) : sse(uc, X(0), src));
            Cond cc = op == TOK_GT || op == TOK_LT ? CC_A : CC_AE;
            jcc(when ? cc : (Cond)(cc ^ 1), target);
        }
    } else {
        done = false;
    }
    binary_unwiden(e, unw);
    return done;
}

/* Jump to target when cond is `when`, else fall through. A comparison, and
 * &&, || and ! over them, branch on the flags directly. */
static void cond_jump(Expr *cond, bool when, int target) {
    int64_t v;
    if (int_leaf(cond, &v)) {
        if ((v != 0) == when) jmp(target);
        return;
    }
    if (cond->kind == EXPR_UNARY_PREFIX && cond->unary_prefix.op == TOK_BANG) {
        cond_jump(cond->unary_prefix.operand, !when, target);
        return;
    }
    if (cond->kind == EXPR_BINARY) {
        int op = cond->binary.op;
        if (op == TOK_AMPAMP || op == TOK_PIPEPIPE) {
            /* a && b is true when both are, a || b false when both are */
            if (when == (op == TOK_PIPEPIPE)) {
                cond_jump(cond->binary.left, when, target);
                cond_jump(cond->binary.right, when, target);
            } else {
                int skip = new_label();
                cond_jump(cond->binary.left, !when, skip);
                cond_jump(cond->binary.right, when, target);
                label(skip);
            }
            return;
        }
        if (cond_compare(cond, when, target)) return;
    }
    gen_expr(cond);
    testl(R(RAX), R(RAX));
    jcc(when ? CC_NE : CC_E, target);
}

/* A branch body (one expression or a block) in its own defer scope. With
 * TAIL_VALUE its value is left in the value registers. */
static void gen_scoped_branch(Expr *branch, int tail) {
    Expr **stmts = &branch;
    int count = 1;
    if (branch->kind == EXPR_BLOCK) { stmts = branch->block.stmts; count = branch->block.count; }
    defer_push(false);
    bool done = gen_stmts(stmts, count, tail);
    if (!done) emit_scope_defers(g_defer);
    defer_pop();
}

static void gen_if(Expr *e) {
    /* `if c then break` (or continue) with no defers to run on the way out:
     * one branch to the loop's label. */
    Expr *then = e->if_expr.then_body;
    if (then->kind == EXPR_BLOCK && then->block.count == 1) then = then->block.stmts[0];
    if (!e->if_expr.else_body && loop_of(0) && !defers_to_loop_pending() &&
        ((then->kind == EXPR_BREAK && !then->break_expr.value && !then->break_expr.label) || then->kind == EXPR_CONTINUE)) {
        cond_jump(e->if_expr.cond, true, then->kind == EXPR_BREAK ? loop_of(0)->brk : loop_of(0)->cont);
        return;
    }
    bool valued = !type_valueless(e->type);
    int lelse = new_label(), lend = new_label();
    if (!e->if_expr.else_body && !valued) {
        cond_jump(e->if_expr.cond, false, lend);
        gen_scoped_branch(e->if_expr.then_body, TAIL_DISCARD);
        label(lend);
        return;
    }
    cond_jump(e->if_expr.cond, false, lelse);
    gen_scoped_branch(e->if_expr.then_body,
                      valued && !type_is_never(e->if_expr.then_body->type) ? TAIL_VALUE : TAIL_DISCARD);
    jmp(lend);
    label(lelse);
    if (e->if_expr.else_body)
        gen_scoped_branch(e->if_expr.else_body,
                          valued && !type_is_never(e->if_expr.else_body->type) ? TAIL_VALUE : TAIL_DISCARD);
    label(lend);
}

static void gen_match(Expr *e, bool tail) {
    Expr *subject = e->match_expr.subject;
    Type *st = conc(subject->type);
    Opnd home;
    int32_t sub;
    if (subject->kind == EXPR_IDENT && subject->ident.is_local && !subject->ident.is_mut &&
        val_kind(st) == VK_AGG &&
        local_find(subject->ident.codegen_name ? subject->ident.codegen_name
                                               : subject->ident.name, &home)) {
        sub = (int32_t)home.disp;       /* a `let` keeps its value: read it where it is */
    } else {
        gen_expr(subject);
        sub = value_to_slot(st);
    }
    bool valued = !type_valueless(e->type);
    bool any_guard = false;
    for (int i = 0; i < e->match_expr.arm_count; i++)
        if (e->match_expr.arms[i].guard) any_guard = true;
    int lend = new_label();
    bool exhausted = false;
    for (int i = 0; i < e->match_expr.arm_count; i++) {
        MatchArm *arm = &e->match_expr.arms[i];
        bool last = i == e->match_expr.arm_count - 1;
        int next = new_label();
        bool test = any_guard || !last;
        int mark = dbg_mark();
        if (arm->tries) {
            /* The guard is tried for each alternative that matches. */
            int hit = new_label();
            g_pat_branch++;
            for (int k = 0; k < arm->try_count; k++) {
                int miss = new_label();
                gen_pat_test(arm->tries[k], sub, st, miss);
                gen_pat_bind(arm->tries[k], sub, st);
                cond_jump(arm->guard, false, miss);
                jmp(hit);
                label(miss);
            }
            g_pat_branch--;
            jmp(next);
            label(hit);
            dbg_pat(arm->tries[0], NULL);
        } else {
            if (test && pattern_has_predicate(arm->pattern))
                gen_pat_test(arm->pattern, sub, st, next);
            gen_pat_bind(arm->pattern, sub, st);
            if (arm->guard) cond_jump(arm->guard, false, next);
        }
        defer_push(false);
        int mode = tail ? TAIL_RETURN : (valued ? TAIL_VALUE : TAIL_DISCARD);
        bool done = gen_stmts(arm->body, arm->body_count, mode);
        if (!done) {
            emit_scope_defers(g_defer);
            if (tail) jmp(g_ret_label);
        }
        defer_pop();
        dbg_close(mark);
        jmp(lend);
        label(next);
        if (!arm->guard && !pattern_has_predicate(arm->pattern)) { exhausted = true; break; }
        if (!any_guard && last) exhausted = true;
    }
    if (!exhausted) call_abort();
    label(lend);
}

/* What a loop's body gets from alloca lasts one iteration: %rsp is kept before
 * the loop and put back at the start of each and after the loop. Returns the
 * slot, or 0 when the body uses no alloca. */
static int32_t stack_save(Expr **body, int count) {
    if (!facts_loop_allocas(body, count)) return 0;
    int32_t sp = slot_alloc(8, 8);
    movq(R(RSP), fp(sp));
    return sp;
}

static void stack_restore(int32_t sp) {
    if (sp) movq(fp(sp), R(RSP));
}

static void gen_loop(Expr *e) {
    LoopCtx lc = { 0, new_label(), new_label(), 0, NULL, g_loop };
    bool valued = e->type && conc(e->type)->kind != TYPE_VOID && !type_valueless(e->type);
    if (valued) {
        lc.res_type = conc(e->type);
        lc.res = val_kind(lc.res_type) == VK_AGG ? temp_alloc(lc.res_type) : slot_alloc(8, 8);
    }
    lc.label = e->loop_expr.label;
    g_loop = &lc;
    int32_t sp = stack_save(e->loop_expr.body, e->loop_expr.body_count);
    if (!lc.label) {
        label(lc.cont);
        stack_restore(sp);
    }
    defer_push(!lc.label);
    g_defer->label = lc.label;
    bool done = gen_stmts(e->loop_expr.body, e->loop_expr.body_count, TAIL_DISCARD);
    if (!done) emit_scope_defers(g_defer);
    defer_pop();
    if (!lc.label) jmp(lc.cont);
    label(lc.brk);
    stack_restore(sp);
    g_loop = lc.parent;
    if (valued) {
        if (val_kind(lc.res_type) == VK_AGG) leaq(fp(lc.res), R(RAX));
        else if (val_kind(lc.res_type) == VK_FLOAT) movq(fp(lc.res), X(0));
        else movq(fp(lc.res), R(RAX));
    }
}

static void gen_break(Expr *value, int out) {
    LoopCtx *l = loop_of(out);
    if (!l) { internal_error(value ? value->loc : (SrcLoc){0}, "break outside a loop"); return; }
    if (value) {
        gen_expr(value);
        if (defers_to_label_pending(out)) {
            Snap sn = snap_save(value->type);
            emit_defers_to_label(out);
            snap_restore(sn);
        }
        if (l->res) {
            if (val_kind(l->res_type) == VK_AGG)
                copy_mem(RBP, l->res, RAX, 0, ty_size(l->res_type));
            else if (val_kind(l->res_type) == VK_FLOAT) movq(X(0), fp(l->res));
            else movq(R(RAX), fp(l->res));
        }
    } else {
        emit_defers_to_label(out);
    }
    jmp(l->brk);
}

static void gen_continue(void) {
    LoopCtx *l = loop_of(0);
    if (!l) return;
    emit_defers_to_loop();
    jmp(l->cont);
}

static void gen_for(Expr *e) {
    LoopCtx lc = { 0, new_label(), new_label(), 0, NULL, g_loop };
    int ltop = new_label();
    if (e->for_expr.range_end) {
        /* The start, into the loop variable (which the end cannot name),
         * then the end, each once. */
        Type *vt = conc(e->for_expr.iter->type);
        const char *vn = e->for_expr.var_codegen_name ? e->for_expr.var_codegen_name : e->for_expr.var;
        Opnd iv = local_home(vn, vt);
        if (iv.kind != OPND_REG || !leaf_to(e->for_expr.iter, (Reg)iv.base)) {
            gen_expr(e->for_expr.iter);
            store_at(vt, iv);
        }
        int64_t n;
        Opnd end;
        if (int_leaf(e->for_expr.range_end, &n) && fits_imm32(n)) {
            end = IMM(n);
        } else {
            gen_expr(e->for_expr.range_end);
            end = fp(slot_alloc(8, 8));
            movq(R(RAX), end);
        }
        int32_t sp = stack_save(e->for_expr.body, e->for_expr.body_count);
        label(ltop);
        stack_restore(sp);
        Opnd cur = iv;
        if (iv.kind != OPND_REG) { load_int(vt, iv); cur = R(RAX); }
        cmpq(end, cur);
        (int_signed(vt) ? jcc(CC_GE, lc.brk) : jcc(CC_AE, lc.brk));
        int mark = dbg_mark();
        dbg_bind(e->for_expr.var, vn, vt, e->loc);
        g_loop = &lc;
        defer_push(true);
        bool done = gen_stmts(e->for_expr.body, e->for_expr.body_count, TAIL_DISCARD);
        if (!done) emit_scope_defers(g_defer);
        defer_pop();
        g_loop = lc.parent;
        dbg_close(mark);
        label(lc.cont);
        if (iv.kind == OPND_REG) {
            addq(IMM(1), iv);       /* below the end before, so within the type after */
        } else {
            load_int(vt, iv);
            addq(IMM(1), R(RAX));
            normalize(vt);
            store_at(vt, iv);
        }
        jmp(ltop);
        label(lc.brk);
        stack_restore(sp);
        return;
    }
    Type *it = conc(e->for_expr.iter->type);
    Type *elem = conc(it->slice.elem);
    int64_t es = ty_size(elem);
    gen_expr(e->for_expr.iter);
    int32_t sl = slot_alloc(16, 8);
    copy_mem(RBP, sl, RAX, 0, 16);
    widen_len(sl);
    int32_t cnt = slot_alloc(8, 8);
    movq(IMM(0), fp(cnt));
    const char *en = e->for_expr.var_pattern ? e->for_expr.elem_tmp
        : (e->for_expr.var_codegen_name ? e->for_expr.var_codegen_name : e->for_expr.var);
    Opnd ev = local_home(en, elem);
    int32_t sp = stack_save(e->for_expr.body, e->for_expr.body_count);
    label(ltop);
    stack_restore(sp);
    movq(fp(cnt), R(RAX));
    cmpq(fp(sl + 8), R(RAX));
    jcc(CC_GE, lc.brk);
    scale_reg(es, RAX);
    addq(fp(sl), R(RAX));
    load_val(elem, M(RAX, 0));
    store_at(elem, ev);
    int mark = dbg_mark();
    if (e->for_expr.var_pattern) gen_pat_bind(e->for_expr.var_pattern, (int32_t)ev.disp, elem);
    else dbg_bind(e->for_expr.var, en, elem, e->loc);
    if (e->for_expr.index_var) {
        const char *in = e->for_expr.index_codegen_name ? e->for_expr.index_codegen_name : e->for_expr.index_var;
        Opnd ix = local_home(in, type_int64());
        movq(fp(cnt), R(RAX));
        movq(R(RAX), ix);
        dbg_bind(e->for_expr.index_var, in, type_int64(), e->loc);
    }
    g_loop = &lc;
    defer_push(true);
    bool done = gen_stmts(e->for_expr.body, e->for_expr.body_count, TAIL_DISCARD);
    if (!done) emit_scope_defers(g_defer);
    defer_pop();
    g_loop = lc.parent;
    dbg_close(mark);
    label(lc.cont);
    incq(fp(cnt));
    jmp(ltop);
    label(lc.brk);
    stack_restore(sp);
}

/* ================================================================
 * Statements
 * ================================================================ */

static void gen_let_value(Expr *s);

static void gen_let(Expr *s) {
    gen_let_value(s);
    Type *t = s->let_expr.let_type ? s->let_expr.let_type : s->let_expr.let_init->type;
    const char *name = s->let_expr.codegen_name ? s->let_expr.codegen_name : s->let_expr.let_name;
    dbg_bind(s->let_expr.let_name, name, conc(t), s->loc);
}

static void gen_let_value(Expr *s) {
    Type *t = s->let_expr.let_type ? s->let_expr.let_type : s->let_expr.let_init->type;
    const char *name = s->let_expr.codegen_name ? s->let_expr.codegen_name : s->let_expr.let_name;
    if (type_valueless(conc(t))) { gen_expr(s->let_expr.let_init); return; }
    Opnd home = local_home(name, conc(t));
    int64_t v;
    if (home.kind == OPND_REG && leaf_to(s->let_expr.let_init, (Reg)home.base)) return;
    if (home.kind == OPND_XMM && float_leaf_to(s->let_expr.let_init, home.base)) return;
    if (val_kind(t) == VK_INT && int_leaf(s->let_expr.let_init, &v) && (int_width(t) < 8 || fits_imm32(v))) {
        x_mov(g_cur, int_width(t), IMM(v), home);
        return;
    }
    gen_expr(s->let_expr.let_init);
    store_at(t, home);
}

static void gen_let_destruct(Expr *s) {
    Type *t = conc(s->let_destruct.init_type);
    gen_expr(s->let_destruct.init);
    int32_t slot = value_to_slot(t);
    gen_pat_bind(s->let_destruct.pattern, slot, t);
}

/* Whether the last statement of a function body is its result. */
static bool tail_returns(Expr *s) {
    if (!type_valueless(s->type)) return true;
    Type *r = conc(g_fn_ret);
    if (!r || r->kind != TYPE_VOID) return false;
    return s->kind == EXPR_CALL || s->kind == EXPR_IF || s->kind == EXPR_MATCH ||
           s->kind == EXPR_BLOCK || s->kind == EXPR_GUARD;
}

static bool gen_block_stmts(Expr **stmts, int count, int tail);

/* Statements of a block in the current defer scope. Returns true when the
 * scope's defers have been emitted (or control cannot reach the end). */
static bool gen_stmts(Expr **stmts, int count, int tail) {
    int mark = dbg_mark();
    bool done = gen_block_stmts(stmts, count, tail);
    dbg_close(mark);
    return done;
}

static bool gen_block_stmts(Expr **stmts, int count, int tail) {
    int value_idx = count > 0 && stmts[count - 1]->kind != EXPR_DEFER ? count - 1 : -1;
    for (int i = 0; i < count; i++) {
        Expr *s = stmts[i];
        bool last = i == count - 1;
        emit_loc(s->loc);
        switch (s->kind) {
        case EXPR_DEFER:
            DA_APPEND(g_defer->defers, g_defer->count, g_defer->cap, s->defer_expr.value);
            continue;
        case EXPR_RETURN:
            gen_return(s->return_expr.value);
            if (last) return true;
            continue;
        case EXPR_BREAK:
            gen_break(s->break_expr.value, s->break_expr.label);
            if (last) return true;
            continue;
        case EXPR_CONTINUE:
            gen_continue();
            if (last) return true;
            continue;
        case EXPR_LET:
            gen_let(s);
            continue;
        case EXPR_LET_DESTRUCT:
            gen_let_destruct(s);
            continue;
        default:
            break;
        }
        if (last && tail == TAIL_RETURN && tail_returns(s)) {
            gen_return(s);
            return true;
        }
        if (last && tail == TAIL_VALUE && i == value_idx && !type_valueless(s->type)) {
            gen_expr(s);
            if (g_defer && g_defer->count > 0) {
                Snap sn = snap_save(s->type);
                emit_scope_defers(g_defer);
                snap_restore(sn);
            }
            return true;
        }
        gen_expr(s);
    }
    return false;
}

static void gen_return(Expr *v) {
    if (v && g_tco_ok && !has_pending_defers()) {
        switch (v->kind) {
        case EXPR_IF:
            if (v->if_expr.else_body || type_valueless(v->type)) {
                int lelse = new_label();
                cond_jump(v->if_expr.cond, false, lelse);
                gen_scoped_branch(v->if_expr.then_body, TAIL_RETURN);
                jmp(g_ret_label);
                label(lelse);
                if (v->if_expr.else_body) gen_scoped_branch(v->if_expr.else_body, TAIL_RETURN);
                jmp(g_ret_label);
                return;
            }
            break;
        case EXPR_MATCH:
            gen_match(v, true);
            jmp(g_ret_label);
            return;
        case EXPR_BLOCK:
            gen_scoped_branch(v, TAIL_RETURN);
            jmp(g_ret_label);
            return;
        case EXPR_CALL:
            if (tail_compatible(v)) {
                if (!gen_call(v, true)) {
                    if (!type_valueless(v->type)) move_to_return_regs();
                    jmp(g_ret_label);
                }
                return;
            }
            break;
        default:
            break;
        }
    }
    if (v) gen_expr(v);
    bool has_value = v && !type_valueless(v->type);
    if (has_pending_defers()) {
        if (has_value) {
            Snap sn = snap_save(v->type);
            emit_defers_to_func();
            snap_restore(sn);
        } else {
            emit_defers_to_func();
        }
    }
    if (has_value) move_to_return_regs();
    jmp(g_ret_label);
}

/* ================================================================
 * The expression dispatcher
 * ================================================================ */

#define PUT_MSG_SYM "fc_put_msg"
static bool g_need_put_msg;

static void gen_assert(Expr *e) {
    int lok = new_label();
    cond_jump(e->assert_expr.condition, true, lok);
    char *text = fmt_escape(e->assert_expr.expr_text ? e->assert_expr.expr_text : "",
                            e->assert_expr.expr_text ? e->assert_expr.expr_text_len : 0);
    if (e->assert_expr.message) {
        /* The shared helper prints the head, a plain string, then the
         * message's len bytes, as the emitted C does: C's %s would stop at a
         * NUL byte inside it. */
        gen_expr(e->assert_expr.message);
        load_len_to(M(RAX, 8), RDX);
        movq(M(RAX, 0), R(RSI));
        char *head = str_sprintf("%s:%d: assertion failed: %.*s: ",
            e->loc.filename ? e->loc.filename : "<unknown>", e->loc.line,
            e->assert_expr.expr_text ? e->assert_expr.expr_text_len : 0,
            e->assert_expr.expr_text ? e->assert_expr.expr_text : "");
        leaq(RIPREL(cstr_label(head), 0), R(RDI));
        free(head);
        g_need_put_msg = true;
        call_sym(PUT_MSG_SYM);
        call_abort();
    } else {
        char *rest = str_sprintf("assertion failed: %s\n", text);
        int m = msg_label(e->loc, rest);
        free(rest);
        movq(GOTREL(asm_sym("stderr")), R(RDI));
        movq(M(RDI, 0), R(RDI));
        leaq(RIPREL(m, 0), R(RSI));
        xorl(R(RAX), R(RAX));
        call_c("fprintf");
        call_abort();
    }
    free(text);
    label(lok);
}

static void gen_enum_of(Expr *e) {
    Type *et = conc(e->enum_of_expr.target);
    Type *ot = conc(e->enum_of_expr.operand->type);
    Type *opt = conc(e->type);
    Type *repr = et->enu.repr ? et->enu.repr : type_int32();
    bool u64_repr = repr->kind == TYPE_UINT64;
    bool op_uwide = ot->kind == TYPE_UINT64 || ot->kind == TYPE_USIZE;
    gen_expr(e->enum_of_expr.operand);
    int32_t t = temp_alloc(opt);
    int32_t vs = slot_alloc(8, 8);
    movq(R(RAX), fp(vs));
    zero_mem(RBP, t, ty_size(opt));
    movq(fp(vs), R(RAX));
    int lnone = new_label(), lfound = new_label();
    if (!u64_repr && op_uwide) { testq(R(RAX), R(RAX)); jcc(CC_S, lnone); }
    if (u64_repr && !op_uwide) { testq(R(RAX), R(RAX)); jcc(CC_S, lnone); }
    for (int i = 0; i < et->enu.variant_count; i++) {
        uint64_t bits = et->enu.variants[i].value_bits;
        int64_t v = u64_repr ? (int64_t)bits : canon_const(bits, repr);
        cmp_rax_imm(v);
        jcc(CC_E, lfound);
    }
    jmp(lnone);
    label(lfound);
    store_int(et, fp(t));
    movb(IMM(1), fp(t + (int32_t)ty_size(et)));
    label(lnone);
    leaq(fp(t), R(RAX));
}

static void gen_error_name(Expr *e) {
    Type *opt = conc(e->type);
    int n = error_code_count();
    int names = errnames_label();
    gen_expr(e->error_name_expr.code);
    int32_t t = temp_alloc(opt);
    int32_t cs = slot_alloc(8, 8);
    movq(R(RAX), fp(cs));
    zero_mem(RBP, t, ty_size(opt));
    int lnone = new_label();
    movq(fp(cs), R(RAX));
    subq(IMM(FC_ERROR_CODE_BASE), R(RAX));
    cmpq(IMM(n), R(RAX));
    jcc(CC_AE, lnone);
    shlq(IMM(4), R(RAX));
    leaq(RIPREL(names, 0), R(RCX));
    addq(R(RCX), R(RAX));
    movq(M(RAX, 0), R(RCX));
    movq(R(RCX), fp(t));
    movq(M(RAX, 8), R(RCX));
    movq(R(RCX), fp(t + 8));
    movb(IMM(1), fp(t + 16));
    label(lnone);
    leaq(fp(t), R(RAX));
}

static void gen_bit_cast(Expr *e) {
    Type *from = conc(e->bit_cast_expr.operand->type), *to = conc(e->bit_cast_expr.target);
    gen_expr(e->bit_cast_expr.operand);
    ValKind fk = val_kind(from), tk = val_kind(to);
    if (fk == VK_FLOAT && tk == VK_INT) {
        (is_f32(from) ? movd(X(0), R(RAX)) : movq(X(0), R(RAX)));
        normalize(to);
    } else if (fk == VK_INT && tk == VK_FLOAT) {
        (is_f32(to) ? movd(R(RAX), X(0)) : movq(R(RAX), X(0)));
    } else if (fk == VK_INT && tk == VK_INT) {
        normalize(to);
    }
}

/* ---- Inline asm ----
 * The backend has no assembler for GCC's templates, so each asm expression is
 * compiled by the C compiler into the shim: a function `fc_asm_<n>` taking
 * one block of 8-byte operand slots (the operands in written order), which
 * holds the same extended asm statement over locals loaded from and stored
 * back to the block. GCC's asm may depend only on its operands, so moving it
 * into a function of its own keeps its meaning, and the call is the memory
 * barrier the C build's "memory" clobber is. A constant input is written into
 * the shim as a literal, as the C build passes it, for immediate constraints. */
static Buf g_inline_asm;    /* the shim's asm functions */
static int g_inline_asm_n;

/* The C type of an asm operand in the shim (x86-64). */
static const char *inline_asm_ctype(Type *t) {
    t = resolve_struct_stub(conc(t));
    if (t->kind == TYPE_ENUM) t = t->enu.repr ? t->enu.repr : type_int32();
    if (type_is_bits_struct(t)) t = t->struc.bits_repr;
    switch (t->kind) {
    case TYPE_INT8: return "int8_t";     case TYPE_UINT8: return "uint8_t";
    case TYPE_INT16: return "int16_t";   case TYPE_UINT16: return "uint16_t";
    case TYPE_INT32: return "int32_t";   case TYPE_UINT32: return "uint32_t";
    case TYPE_INT64: case TYPE_ISIZE: return "int64_t";
    case TYPE_UINT64: case TYPE_USIZE: return "uint64_t";
    case TYPE_FLOAT32: return "float";   case TYPE_FLOAT64: return "double";
    case TYPE_BOOL: return "_Bool";
    default: return "void *";
    }
}

/* Literal source text as a C string literal body. */
static void inline_asm_lit(Buf *b, const char *s, int slen) {
    int n = decode_str_lit(s, slen, NULL);
    unsigned char *bytes = xmalloc(n > 0 ? (size_t)n : 1);
    decode_str_lit(s, slen, bytes);
    for (int i = 0; i < n; i++) {
        unsigned char c = bytes[i];
        if (c == '\\' || c == '"') buf_printf(b, "\\%c", c);
        else if (c == '?') buf_puts(b, "\\?");
        else if (c < 0x20 || c >= 0x7f) buf_printf(b, "\\%03o", c);
        else buf_printf(b, "%c", c);
    }
    free(bytes);
}

/* An integer input whose value is known at compile time (a literal, an enum
 * variant, a C constant, size_of, a type property, a const type parameter or
 * operators over them), which the C build's compiler sees as a constant too. */
static bool inline_asm_const(Expr *v, int64_t *iv) {
    bool isf;
    double fv;
    if (val_kind(v->type) != VK_INT) return false;
    return int_leaf(v, iv) || (const_num(v, &isf, iv, &fv) && !isf);
}

/* An atomic read-modify-write: the pointer, then the operands, in written
 * order, and one locked instruction, which leaves the value *p held before
 * in %rax (cmpxchg leaves it there whether or not it stored). On x86 every
 * locked instruction is a full barrier, so acquire-release needs no fence. */
static void gen_atomic_rmw(Expr *e) {
    Type *cell = e->type;
    int w = int_width(cell);
    AtomicRmwOp op = e->atomic_rmw.op;
    gen_expr(e->atomic_rmw.ptr);
    int32_t sp = spill_push();
    movq(R(RAX), fp(sp));
    gen_expr(e->atomic_rmw.value);
    if (op == RMW_CAS) {
        int32_t sv = spill_push();
        movq(R(RAX), fp(sv));
        gen_expr(e->atomic_rmw.desired);
        movq(R(RAX), R(RCX));
        movq(fp(sv), R(RAX));
        spill_pop();
        movq(fp(sp), R(RDX));
        spill_pop();
        x_cmpxchg(g_cur, w, R(RCX), M(RDX, 0));
    } else {
        movq(fp(sp), R(RDX));
        spill_pop();
        if (op == RMW_FETCH_SUB) negq(R(RAX));
        if (op == RMW_EXCHANGE) x_xchg(g_cur, w, R(RAX), M(RDX, 0));
        else x_xadd(g_cur, w, R(RAX), M(RDX, 0));
    }
    normalize(cell);
}

static void gen_inline_asm(Expr *e) {
    int n = e->asm_expr.op_count;
    AsmOperand *ops = e->asm_expr.ops;
    int32_t blk = slot_alloc(8 * (n > 0 ? n : 1), 8);
    for (int i = 0; i < n; i++) {
        if (ops[i].kind != ASM_INOUT && ops[i].kind != ASM_IN) continue;
        int64_t cv;
        if (ops[i].kind == ASM_IN && inline_asm_const(ops[i].value, &cv)) continue;
        gen_expr(ops[i].value);
        store_val(ops[i].value->type, RBP, blk + 8 * i);
    }
    /* The shim's table keeps the name, so it lives in the arena. */
    const char *name = arena_sprintf(g_arena, "fc_asm_%d", g_inline_asm_n++);
    Buf *b = &g_inline_asm;
    buf_printf(b, "static void %s(unsigned char *_b) {\n", name);
    for (int i = 0; i < n; i++) {
        AsmOperand *op = &ops[i];
        Type *t = op->kind == ASM_OUT ? op->type : op->value ? op->value->type : NULL;
        if (!t) continue;
        const char *ct = inline_asm_ctype(t);
        int64_t cv;
        if (op->kind == ASM_OUT) buf_printf(b, "    %s _o%d;\n", ct, i);
        else if (op->kind == ASM_INOUT || !inline_asm_const(op->value, &cv))
            buf_printf(b, "    %s _o%d = *(%s *)(_b + %d);\n", ct, i, ct, 8 * i);
    }
    buf_puts(b, "    __asm__ __volatile__(\"");
    for (int i = 0; i < e->asm_expr.line_count; i++) {
        if (i > 0) buf_puts(b, "\\n\\t");
        inline_asm_lit(b, e->asm_expr.lines[i], e->asm_expr.line_lens[i]);
    }
    buf_puts(b, "\" :");
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (ops[i].kind != ASM_OUT && ops[i].kind != ASM_INOUT) continue;
        buf_printf(b, "%s \"%c", k++ ? "," : "", ops[i].kind == ASM_OUT ? '=' : '+');
        inline_asm_lit(b, ops[i].text, ops[i].text_len);
        buf_printf(b, "\"(_o%d)", i);
    }
    buf_puts(b, " :");
    k = 0;
    for (int i = 0; i < n; i++) {
        if (ops[i].kind != ASM_IN) continue;
        buf_printf(b, "%s \"", k++ ? "," : "");
        inline_asm_lit(b, ops[i].text, ops[i].text_len);
        Expr *v = ops[i].value;
        const char *ct = inline_asm_ctype(v->type);
        int64_t cv;
        if (inline_asm_const(v, &cv))
            buf_printf(b, "\"((%s)0x%llxULL)", ct, (unsigned long long)cv);
        else
            buf_printf(b, "\"(_o%d)", i);
    }
    buf_puts(b, " : \"memory\", \"cc\"");
    for (int i = 0; i < n; i++) {
        if (ops[i].kind != ASM_CLOBBER) continue;
        buf_puts(b, ", \"");
        inline_asm_lit(b, ops[i].text, ops[i].text_len);
        buf_puts(b, "\"");
    }
    buf_puts(b, ");\n");
    for (int i = 0; i < n; i++)
        if (ops[i].kind == ASM_OUT || ops[i].kind == ASM_INOUT)
            buf_printf(b, "    *(%s *)(_b + %d) = _o%d;\n",
                inline_asm_ctype(ops[i].kind == ASM_OUT ? ops[i].type : ops[i].value->type),
                8 * i, i);
    buf_puts(b, "}\n");
    leaq(fp(blk), R(RDI));
    call_ind(RIPREL(xp_sym(shim_ref(name)), 0));
    Type *rt = conc(e->type);
    if (val_kind(rt) != VK_AGG || type_is_bits_struct(rt)) {
        for (int i = 0; i < n; i++)
            if (ops[i].kind == ASM_OUT || ops[i].kind == ASM_INOUT) {
                load_val(rt, fp(blk + 8 * i));
                break;
            }
        return;
    }
    Layout *L = agg_layout(rt);
    int32_t t = temp_alloc(rt);
    k = 0;
    for (int i = 0; i < n && k < L->n; i++) {
        if (ops[i].kind != ASM_OUT && ops[i].kind != ASM_INOUT) continue;
        load_val(L->ftype[k], fp(blk + 8 * i));
        store_val(L->ftype[k], RBP, t + L->off[k]);
        k++;
    }
    leaq(fp(t), R(RAX));
}

static void gen_expr(Expr *e) {
    if (stack_exhausted(e)) return;
    switch (e->kind) {
    case EXPR_STATIC_ASSERT: case EXPR_VOID_LIT:
        return;
    case EXPR_TYPE_VAR_REF: {
        Type tv = { 0 };
        tv.kind = TYPE_TYPE_VAR;
        tv.type_var.name = e->type_var_ref.name;
        Type *b = subst_resolve(&tv);
        if (e->type_var_ref.is_const_param && b && b->kind == TYPE_CONST_INT) {
            mov_imm(b->const_int.value);
            return;
        }
        internal_error(e->loc, "unresolved type variable %s", e->type_var_ref.name);
        return;
    }
    case EXPR_INT_LIT:
        mov_imm(canon_const(e->int_lit.value, e->int_lit.lit_type ? e->int_lit.lit_type : e->type));
        return;
    case EXPR_FLOAT_LIT:
        float_const(e->float_lit.value, e->float_lit.lit_type->kind == TYPE_FLOAT32);
        return;
    case EXPR_BOOL_LIT: mov_imm(e->bool_lit.value ? 1 : 0); return;
    case EXPR_CHAR_LIT: mov_imm(e->char_lit.value); return;
    case EXPR_STRING_LIT: {
        int n;
        unsigned char *b = decode_lit(e->string_lit.value, e->string_lit.length, &n);
        leaq(RIPREL(strhdr_label(b, n), 0), R(RAX));
        free(b);
        return;
    }
    case EXPR_CSTRING_LIT: {
        int n;
        unsigned char *b = decode_lit(e->cstring_lit.value, e->cstring_lit.length, &n);
        leaq(RIPREL(str_label(b, n), 0), R(RAX));
        free(b);
        return;
    }
    case EXPR_IDENT: gen_ident(e); return;
    case EXPR_BINARY: gen_binary(e); return;
    case EXPR_UNARY_PREFIX: gen_unary_prefix(e); return;
    case EXPR_UNARY_POSTFIX: gen_unary_postfix(e); return;
    case EXPR_CALL: gen_call(e, false); return;
    case EXPR_IF: gen_if(e); return;
    case EXPR_BLOCK: {
        defer_push(false);
        bool done = gen_stmts(e->block.stmts, e->block.count,
                              type_valueless(e->type) ? TAIL_DISCARD : TAIL_VALUE);
        if (!done) emit_scope_defers(g_defer);
        defer_pop();
        return;
    }
    case EXPR_GUARD: {
        bool sg = g_guards_suppressed, so = g_overflow_checked;
        if (e->guard.is_overflow_axis) g_overflow_checked = e->guard.enable;
        else g_guards_suppressed = !e->guard.enable;
        gen_expr(e->guard.body);
        g_guards_suppressed = sg;
        g_overflow_checked = so;
        return;
    }
    case EXPR_CAST: gen_cast(e); return;
    case EXPR_FIELD: gen_field(e); return;
    case EXPR_DEREF_FIELD: gen_deref_field(e); return;
    case EXPR_INDEX: {
        Type *ot = conc(e->index.object->type), *mt;
        Opnd m;
        if (fixed_place(e, &m, &mt)) { load_val(mt, m); return; }
        if (ot->kind == TYPE_SLICE) { load_val(e->type, gen_slice_elem(e, true)); return; }
        if (ot->kind == TYPE_POINTER) { load_val(e->type, gen_ptr_elem(e, true)); return; }
        gen_addr(e);
        if (!(ot->kind == TYPE_STRUCT && ot->struc.is_tuple) || val_kind(e->type) != VK_AGG)
            load_val(e->type, M(RAX, 0));
        return;
    }
    case EXPR_SLICE: {
        Type *ot = conc(e->slice.object->type);
        int64_t es = ty_size(ot->slice.elem);
        gen_expr(e->slice.object);
        int32_t sh = slot_alloc(16, 8);
        copy_mem(RBP, sh, RAX, 0, 16);
        widen_len(sh);
        int32_t lo = slot_alloc(8, 8);
        if (e->slice.lo) gen_expr(e->slice.lo); else xorl(R(RAX), R(RAX));
        movq(R(RAX), fp(lo));
        if (e->slice.hi) gen_expr(e->slice.hi); else movq(fp(sh + 8), R(RAX));
        movq(fp(lo), R(RCX));
        if (!(g_guards_suppressed && facts_guard_governs(e, subst_resolve))) {
            int m = msg_label(e->loc, "subslice out of range: lo=%lld hi=%lld len=%lld\n");
            int l = fail_begin();
            movq(R(RCX), R(RDX));
            movq(R(RAX), R(RCX));
            movq(fp(sh + 8), R(R8));
            fail_end(m);
            cmpq(R(RAX), R(RCX));
            jcc(CC_A, l);
            cmpq(fp(sh + 8), R(RAX));
            jcc(CC_A, l);
        }
        int32_t t = slot_alloc(16, 8);
        subq(R(RCX), R(RAX));
        movq(R(RAX), fp(t + 8));
        scale_reg(es, RCX);
        addq(fp(sh), R(RCX));
        movq(R(RCX), fp(t));
        leaq(fp(t), R(RAX));
        return;
    }
    case EXPR_SOME: gen_some(e); return;
    case EXPR_OK: gen_ok(e); return;
    case EXPR_ERR: gen_err(e); return;
    case EXPR_ERROR_NAME: gen_error_name(e); return;
    case EXPR_ARRAY_LIT: gen_array_lit(e, false); return;
    case EXPR_SLICE_LIT: gen_slice_lit(e); return;
    case EXPR_STRUCT_LIT: gen_struct_lit(e); return;
    case EXPR_TUPLE_LIT: gen_tuple_lit(e); return;
    case EXPR_LOOP: gen_loop(e); return;
    case EXPR_FOR: gen_for(e); return;
    case EXPR_MATCH: gen_match(e, false); return;
    case EXPR_BREAK: gen_break(e->break_expr.value, e->break_expr.label); return;
    case EXPR_CONTINUE: gen_continue(); return;
    case EXPR_RETURN: gen_return(e->return_expr.value); return;
    case EXPR_IGNORE: gen_expr(e->ignore_expr.value); return;
    case EXPR_YIELD: case EXPR_YIELD_ALL:
        internal_error(e->loc, "yield reached the native backend");
        return;
    case EXPR_DEFER:
        internal_error(e->loc, "defer emitted as an expression");
        return;
    case EXPR_SIZE_OF: mov_imm(ty_size(e->size_of_expr.target)); return;
    case EXPR_ALIGN_OF: mov_imm(ty_align(e->align_of_expr.target)); return;
    case EXPR_BIT_CAST: gen_bit_cast(e); return;
    case EXPR_HASH: gen_hash(e); return;
    case EXPR_ENUM_OF: gen_enum_of(e); return;
    case EXPR_DEFAULT: gen_default(e->default_expr.target); return;
    case EXPR_FREE: gen_free(e); return;
    case EXPR_ASSERT: gen_assert(e); return;
    case EXPR_ATOMIC_LOAD:
        gen_expr(e->atomic_load.ptr);
        load_val(e->type, M(RAX, 0));
        return;
    case EXPR_ATOMIC_STORE: {
        gen_expr(e->atomic_store.ptr);
        int32_t s = spill_push();
        movq(R(RAX), fp(s));
        gen_expr(e->atomic_store.value);
        movq(fp(s), R(RDX));
        spill_pop();
        store_val(e->atomic_store.value->type, RDX, 0);
        /* Every access is a real memory operation here, so a volatile store
         * is a plain one; a release store also orders what follows. */
        if (!e->atomic_store.is_volatile) mfence();
        return;
    }
    case EXPR_ATOMIC_RMW: gen_atomic_rmw(e); return;
    case EXPR_ASM: gen_inline_asm(e); return;
    case EXPR_ALLOC: gen_alloc(e); return;
    case EXPR_ASSIGN: gen_assign(e); return;
    case EXPR_LET: gen_let(e); return;
    case EXPR_LET_DESTRUCT: gen_let_destruct(e); return;
    case EXPR_FUNC: gen_func_value(e); return;
    case EXPR_FN_INST: leaq(RIPREL(fnval_label(fn_inst_c_name(e)), 0), R(RAX)); return;
    case EXPR_INTERP_STRING: gen_interp(e, NULL, 0); return;
    case EXPR_ERROR:
        internal_error(e->loc, "parse-error node reached codegen");
        return;
    }
}

/* ================================================================
 * Frame escapes: whether a tail call could see this frame
 * ================================================================ */

static bool frame_escapes(Expr *e);

static bool fe_pred(Expr *child, void *ctx) { (void)ctx; return frame_escapes(child); }

/* Whether an lvalue's storage is in the frame (a local, or a field of one). */
static bool fe_root_local(Expr *e) {
    while (e) {
        switch (e->kind) {
        case EXPR_IDENT: return e->ident.is_local;
        case EXPR_FIELD:
            if (e->field.codegen_name) return false;
            e = e->field.object;
            break;
        case EXPR_INDEX: {
            Type *ot = e->index.object->type;
            if (ot && ot->kind == TYPE_STRUCT && ot->struc.is_tuple) { e = e->index.object; break; }
            return false;
        }
        case EXPR_DEREF_FIELD: return false;
        case EXPR_UNARY_PREFIX: if (e->unary_prefix.op == TOK_STAR) return false; return true;
        case EXPR_GUARD: e = e->guard.body; break;
        default: return true;
        }
    }
    return true;
}

static bool frame_escapes(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op == TOK_AMP && !fn_static_target(e->unary_prefix.operand) &&
            fe_root_local(e->unary_prefix.operand))
            return true;
        break;
    case EXPR_ARRAY_LIT:
        return !e->array_lit.is_const;   /* a `const` one is static data */
    case EXPR_INTERP_STRING:
        return true;
    case EXPR_ALLOC: {
        if (e->alloc_expr.is_stack) return true;
        if (frame_escapes(e->alloc_expr.allocator)) return true;
        if (frame_escapes(e->alloc_expr.size_expr)) return true;
        Expr *init = e->alloc_expr.init_expr;
        if (!init) return false;
        if (init->kind == EXPR_ARRAY_LIT || init->kind == EXPR_INTERP_STRING ||
            init->kind == EXPR_FUNC)
            return init->kind == EXPR_FUNC ? false : expr_any_child(init, fe_pred, NULL);
        return frame_escapes(init);
    }
    case EXPR_FUNC:
        return e->func.capture_count > 0 && !e->func.heap_alloc;
    case EXPR_FIELD:
        if (e->field.fixed_array_type && fe_root_local(e->field.object)) return true;
        break;
    default:
        break;
    }
    return expr_any_child(e, fe_pred, NULL);
}

/* ================================================================
 * Functions
 * ================================================================ */

/* ---- Register locals ----
 * Before a function's code is generated, its locals are ranked by how
 * often they are read or written, a use inside a loop counting eight times
 * one outside it, and integer locals whose address is never taken get the
 * callee-saved registers, most used first. A call leaves those intact, so
 * nothing is kept around calls; the cost is saving and restoring each
 * register the function uses, which the uses of its locals must outweigh.
 *
 * Locals share a register when their live ranges are apart. The walk
 * numbers the nodes in source order; a local is live from its binding (after
 * its initializer) to its last use, and through the end of every loop that
 * uses it but does not bind it, since the next iteration reads it again. A
 * use inside a defer, which runs at the scope's exits, counts as live to the
 * function's end. A few reads come later than their place in the source,
 * and the range covers them: a container found without code is indexed
 * after its index is evaluated, an assignment's target is found after its
 * value, and an argument may be read when the call is made (arg_at_call).
 * Otherwise code runs in source order, except for loops and defers, so a
 * local is never read outside its range.
 *
 * Float locals get %xmm8-%xmm15, which nothing else uses but a callee, so
 * only a local whose range no call falls inside can have one; they cost no
 * saving. The walk records where calls happen: after the operands for a
 * call, or anywhere in a node's span for one that calls midway (alloc). A
 * call in a defer counts where the defer is written: a local live at an exit
 * that runs it is live there too, as it was bound before and is used
 * after. */

typedef struct {
    const char *name;
    int64_t weight;
    int def, last;          /* the live range, in walk positions */
    bool bound, ok, addr;   /* addr: its address is taken */
    bool is_float;
} RegCand;

typedef struct { int lo, hi; } PosSpan;

typedef struct {
    RegCand *c;
    int n, cap;
    HMap idx;
    int pos;                /* the walk position */
    int in_defer;
    PosSpan *calls;         /* where calls happen */
    int ncalls, capcalls;
} RegCands;

enum { REG_MIN_WEIGHT = 3, POS_END = 1 << 30 };

static int64_t ra_weight(int depth) { return (int64_t)1 << (3 * (depth < 10 ? depth : 10)); }

static RegCand *ra_cand(RegCands *rc, const char *name) {
    size_t n = strlen(name);
    HEnt *e = hmap_get(&rc->idx, name, n);
    if (e) return &rc->c[e->val];
    RegCand c = { name, 0, rc->pos, rc->pos, false, true, false, false };
    DA_APPEND(rc->c, rc->n, rc->cap, c);
    hmap_put(&rc->idx, name, n)->val = rc->n - 1;
    return &rc->c[rc->n - 1];
}

static void ra_use(RegCands *rc, const char *name, int depth) {
    RegCand *c = ra_cand(rc, name);
    c->weight += ra_weight(depth);
    int at = rc->in_defer ? POS_END : rc->pos;
    if (at > c->last) c->last = at;
}

/* A binding site: where gen_* gives the name its home. */
static void ra_bind(RegCands *rc, const char *name, Type *t, int depth) {
    RegCand *c = ra_cand(rc, name);
    if (!c->bound) c->def = rc->pos;
    c->bound = true;
    ValKind k = val_kind(t);
    if (k != VK_INT && k != VK_FLOAT) c->ok = false;
    if (k == VK_FLOAT) c->is_float = true;
    c->weight += ra_weight(depth);
    if (rc->pos > c->last) c->last = rc->pos;
}

/* The bindings of a pattern over a value of type t, as gen_pat_bind makes
 * them. */
static void ra_pat(RegCands *rc, Pattern *pat, Type *t, int depth) {
    t = conc(t);
    switch (pat->kind) {
    case PAT_BINDING:
        ra_bind(rc, pat->binding.codegen_name ? pat->binding.codegen_name : pat->binding.name, t, depth);
        return;
    case PAT_OR:
        for (int i = 0; i < pat->or_pat.alt_count; i++) ra_pat(rc, pat->or_pat.alts[i], t, depth);
        return;
    case PAT_SOME:
        if (pat->some_pat.inner) ra_pat(rc, pat->some_pat.inner, t->option.inner, depth);
        return;
    case PAT_OK:
        if (pat->some_pat.inner) ra_pat(rc, pat->some_pat.inner, t->result.inner, depth);
        return;
    case PAT_ERR:
        if (pat->some_pat.inner) ra_pat(rc, pat->some_pat.inner, type_int32(), depth);
        return;
    case PAT_VARIANT:
        if (pat->variant.payload && t->kind == TYPE_UNION) {
            Type *pt = union_variant_payload(t, pat->variant.variant);
            if (pt) ra_pat(rc, pat->variant.payload, pt, depth);
        }
        return;
    case PAT_STRUCT:
        for (int i = 0; i < pat->struc.field_count; i++) {
            int64_t fo; Type *ft; ExtField *x;
            if (field_info_x(t, pat->struc.fields[i].name, &fo, &ft, &x))
                ra_pat(rc, pat->struc.fields[i].pattern, ft, depth);
        }
        return;
    case PAT_TUPLE:
        for (int i = 0; i < pat->tuple_pat.pattern_count; i++) {
            int64_t fo;
            ra_pat(rc, pat->tuple_pat.patterns[i], tuple_elem_type(pat, t, i, &fo), depth);
        }
        return;
    default:
        return;
    }
}

/* &e: the local whose storage it addresses, if any, cannot be a register. */
static void ra_addr(RegCands *rc, Expr *e) {
    for (;;) {
        switch (e->kind) {
        case EXPR_GUARD: e = e->guard.body; continue;
        case EXPR_FIELD:
            if (e->field.codegen_name) return;
            e = e->field.object;
            continue;
        case EXPR_INDEX: {
            Type *ot = conc(e->index.object->type);
            if (ot->kind != TYPE_STRUCT || !ot->struc.is_tuple) return;
            e = e->index.object;
            continue;
        }
        case EXPR_IDENT:
            if (e->ident.is_local) {
                RegCand *c = ra_cand(rc, e->ident.codegen_name ? e->ident.codegen_name : e->ident.name);
                c->ok = false;
                c->addr = true;
            }
            return;
        default:
            return;
        }
    }
}

/* A loop from walk position start to here: a local it uses but that is
 * bound before it stays live to its end. */
static void ra_loop_end(RegCands *rc, int start) {
    for (int i = 0; i < rc->n; i++) {
        RegCand *c = &rc->c[i];
        if (c->def < start && c->last >= start && c->last < rc->pos) c->last = rc->pos;
    }
}

static bool pat_has_string(Pattern *p) {
    if (p->kind == PAT_STRING_LIT) return true;
    switch (p->kind) {
    case PAT_SOME: case PAT_OK: case PAT_ERR:
        return p->some_pat.inner && pat_has_string(p->some_pat.inner);
    case PAT_VARIANT:
        return p->variant.payload && pat_has_string(p->variant.payload);
    case PAT_STRUCT:
        for (int i = 0; i < p->struc.field_count; i++)
            if (pat_has_string(p->struc.fields[i].pattern)) return true;
        return false;
    case PAT_TUPLE:
        for (int i = 0; i < p->tuple_pat.pattern_count; i++)
            if (pat_has_string(p->tuple_pat.patterns[i])) return true;
        return false;
    case PAT_OR:
        for (int i = 0; i < p->or_pat.alt_count; i++)
            if (pat_has_string(p->or_pat.alts[i])) return true;
        return false;
    default:
        return false;
    }
}

/* Whether the code for e itself calls a function: 1 once its operands are
 * evaluated, 2 at some point among them, 0 not at all (a failure path that
 * calls and does not return aside). Every kind is listed, so a new one
 * cannot be missed. */
static int ra_calls(Expr *e) {
    switch (e->kind) {
    case EXPR_CALL: case EXPR_FREE: case EXPR_INTERP_STRING: case EXPR_ASM:
        return 1;
    case EXPR_ALLOC:
        return 2;
    case EXPR_CAST: {
        Type *from = conc(e->cast.operand->type), *to = conc(e->cast.target);
        return is_cstr_type(from) && is_str_type(to);
    }
    case EXPR_BINARY:
        return op_calls_eq(e->binary.op, e->binary.left->type) ||
               op_calls_cmp(e->binary.op, e->binary.left->type);
    case EXPR_HASH:
        return needs_eq_func(e->hash_expr.operand->type);
    case EXPR_MATCH:            /* a string pattern compares with memcmp */
        for (int i = 0; i < e->match_expr.arm_count; i++)
            if (pat_has_string(e->match_expr.arms[i].pattern)) return 2;
        return 0;
    case EXPR_INT_LIT: case EXPR_FLOAT_LIT: case EXPR_BOOL_LIT: case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT: case EXPR_CSTRING_LIT: case EXPR_VOID_LIT: case EXPR_IDENT:
    case EXPR_UNARY_PREFIX: case EXPR_UNARY_POSTFIX: case EXPR_FIELD: case EXPR_INDEX:
    case EXPR_SLICE: case EXPR_IF: case EXPR_LOOP: case EXPR_FOR: case EXPR_BREAK:
    case EXPR_CONTINUE: case EXPR_RETURN: case EXPR_BLOCK: case EXPR_FUNC:
    case EXPR_STRUCT_LIT: case EXPR_TUPLE_LIT: case EXPR_ARRAY_LIT: case EXPR_SLICE_LIT:
    case EXPR_SIZE_OF: case EXPR_ALIGN_OF: case EXPR_BIT_CAST: case EXPR_ENUM_OF:
    case EXPR_DEFAULT: case EXPR_ASSIGN: case EXPR_SOME: case EXPR_OK: case EXPR_ERR:
    case EXPR_ERROR_NAME: case EXPR_DEREF_FIELD: case EXPR_LET: case EXPR_LET_DESTRUCT:
    case EXPR_TYPE_VAR_REF: case EXPR_ASSERT: case EXPR_STATIC_ASSERT: case EXPR_DEFER:
    case EXPR_IGNORE: case EXPR_YIELD: case EXPR_YIELD_ALL:
    case EXPR_ATOMIC_LOAD: case EXPR_ATOMIC_STORE: case EXPR_ATOMIC_RMW:
    case EXPR_GUARD: case EXPR_FN_INST:
    case EXPR_ERROR:
        return 0;
    }
    return 2;
}

/* The local a place found without code (fixed_place) is based on, if any. */
static Expr *place_root(Expr *e) {
    for (;;) {
        switch (e->kind) {
        case EXPR_GUARD: e = e->guard.body; continue;
        case EXPR_CAST: e = e->cast.operand; continue;
        case EXPR_FIELD: case EXPR_DEREF_FIELD:
            if (e->field.codegen_name || !e->field.object) return NULL;
            e = e->field.object;
            continue;
        case EXPR_INDEX: {
            Type *ot = conc(e->index.object->type);
            if (ot->kind != TYPE_STRUCT || !ot->struc.is_tuple) return NULL;
            e = e->index.object;
            continue;
        }
        case EXPR_IDENT:
            return e->ident.is_local ? e : NULL;
        default:
            return NULL;
        }
    }
}

/* A place read after the code that follows it in the source: its local is
 * live to here. */
static void ra_read_late(RegCands *rc, Expr *place) {
    Expr *id = place_root(place);
    if (!id) return;
    RegCand *c = ra_cand(rc, id->ident.codegen_name ? id->ident.codegen_name : id->ident.name);
    if (rc->pos > c->last) c->last = rc->pos;
}

static void ra_call_at(RegCands *rc, int lo, int hi) {
    PosSpan sp = { lo, hi };
    DA_APPEND(rc->calls, rc->ncalls, rc->capcalls, sp);
}

/* Whether a call happens while c is live. */
static bool ra_crosses_call(RegCands *rc, RegCand *c) {
    for (int i = 0; i < rc->ncalls; i++)
        if (c->def < rc->calls[i].hi && c->last > rc->calls[i].lo) return true;
    return false;
}

static void ra_expr(RegCands *rc, Expr *e, int depth);

typedef struct { RegCands *rc; int depth; } RaWalk;

static void ra_child(Expr *e, void *ctx) { RaWalk *w = ctx; ra_expr(w->rc, e, w->depth); }

static void ra_body(RegCands *rc, Expr **body, int n, int depth) {
    for (int i = 0; i < n; i++) ra_expr(rc, body[i], depth);
}

static void ra_node(RegCands *rc, Expr *e, int depth);

static void ra_expr(RegCands *rc, Expr *e, int depth) {
    if (!e) return;
    int start = ++rc->pos;
    ra_node(rc, e, depth);
    switch (e->kind) {
    case EXPR_INDEX: rc->pos++; ra_read_late(rc, e->index.object); break;
    case EXPR_ASSIGN: rc->pos++; ra_read_late(rc, e->assign.target); break;
    case EXPR_CALL:
        rc->pos++;
        for (int i = 0; i < e->call.arg_count; i++) ra_read_late(rc, e->call.args[i]);
        break;
    default: break;
    }
    switch (ra_calls(e)) {
    case 1: rc->pos++; ra_call_at(rc, rc->pos, rc->pos); break;
    case 2: rc->pos++; ra_call_at(rc, start, rc->pos); break;
    default: break;
    }
}

static void ra_node(RegCands *rc, Expr *e, int depth) {
    if (stack_exhausted(e)) return;
    switch (e->kind) {
    case EXPR_IDENT:
        if (e->ident.is_local) ra_use(rc, e->ident.codegen_name ? e->ident.codegen_name : e->ident.name, depth);
        return;
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op == TOK_AMP) ra_addr(rc, e->unary_prefix.operand);
        break;
    case EXPR_FUNC:             /* a function of its own; the captures are read here */
        for (int i = 0; i < e->func.capture_count; i++) {
            Capture *c = &e->func.captures[i];
            ra_use(rc, c->codegen_name, depth);
            if (c->take_address) {      /* its address goes into the context */
                RegCand *rcand = ra_cand(rc, c->codegen_name);
                rcand->ok = false;
                rcand->addr = true;
            }
        }
        return;
    case EXPR_LET: {
        ra_expr(rc, e->let_expr.let_init, depth);
        rc->pos++;
        Type *t = conc(e->let_expr.let_type ? e->let_expr.let_type : e->let_expr.let_init->type);
        if (!type_valueless(t))
            ra_bind(rc, e->let_expr.codegen_name ? e->let_expr.codegen_name : e->let_expr.let_name, t, depth);
        return;
    }
    case EXPR_LET_DESTRUCT:
        ra_expr(rc, e->let_destruct.init, depth);
        rc->pos++;
        ra_pat(rc, e->let_destruct.pattern, e->let_destruct.init_type, depth);
        return;
    case EXPR_MATCH:
        ra_expr(rc, e->match_expr.subject, depth);
        for (int i = 0; i < e->match_expr.arm_count; i++) {
            MatchArm *arm = &e->match_expr.arms[i];
            int start = ++rc->pos;
            ra_pat(rc, arm->pattern, e->match_expr.subject->type, depth);
            ra_expr(rc, arm->guard, depth);
            if (arm->tries) {   /* the guard's code repeats, as a loop's would */
                rc->pos++;
                ra_loop_end(rc, start);
            }
            ra_body(rc, arm->body, arm->body_count, depth);
        }
        return;
    case EXPR_DEFER:
        rc->in_defer++;
        ra_expr(rc, e->defer_expr.value, depth);
        rc->in_defer--;
        return;
    case EXPR_LOOP: {
        if (e->loop_expr.label) {
            ra_body(rc, e->loop_expr.body, e->loop_expr.body_count, depth);
            rc->pos++;
            return;
        }
        int start = ++rc->pos;
        ra_body(rc, e->loop_expr.body, e->loop_expr.body_count, depth + 1);
        rc->pos++;
        ra_loop_end(rc, start);
        return;
    }
    case EXPR_FOR: {
        /* A range's start goes into the loop variable before the end is
         * evaluated (gen_for). */
        int in = depth + 1;
        const char *vn = e->for_expr.var_codegen_name ? e->for_expr.var_codegen_name : e->for_expr.var;
        ra_expr(rc, e->for_expr.iter, depth);
        rc->pos++;
        if (e->for_expr.range_end) ra_bind(rc, vn, conc(e->for_expr.iter->type), in);
        ra_expr(rc, e->for_expr.range_end, depth);
        int start = ++rc->pos;
        if (e->for_expr.range_end) {
            ra_use(rc, vn, in);             /* the test and the step */
            ra_use(rc, vn, in);
        } else {
            Type *elem = conc(conc(e->for_expr.iter->type)->slice.elem);
            if (e->for_expr.var_pattern) ra_pat(rc, e->for_expr.var_pattern, elem, in);
            else ra_bind(rc, vn, elem, in);
            if (e->for_expr.index_var)
                ra_bind(rc, e->for_expr.index_codegen_name ? e->for_expr.index_codegen_name
                                                           : e->for_expr.index_var, type_int64(), in);
        }
        ra_body(rc, e->for_expr.body, e->for_expr.body_count, in);
        rc->pos++;
        ra_loop_end(rc, start);
        return;
    }
    default:
        break;
    }
    RaWalk w = { rc, depth };
    expr_for_each_child(e, ra_child, &w);
}

/* Most used first; then in source order, for a stable choice. */
static int ra_heavier(const void *a, const void *b) {
    const RegCand *x = *(RegCand *const *)a, *y = *(RegCand *const *)b;
    if (x->weight != y->weight) return x->weight > y->weight ? -1 : 1;
    return x < y ? -1 : x > y;
}

/* Choose the function's register locals and give each register used a
 * save slot. */
static void assign_registers(FnSpec *f) {
    RegCands rc = { 0 };
    for (int i = 0; i < f->nparams; i++) {
        Param *p = &f->params[i];
        ra_bind(&rc, p->codegen_name ? p->codegen_name : p->name, conc(p->type), 0);
    }
    if (f->lambda) {
        for (int i = 0; i < f->lambda->func.capture_count; i++) {
            Capture *c = &f->lambda->func.captures[i];
            ra_bind(&rc, c->codegen_name, conc(c->type), 0);
        }
        if (f->lambda->func.self_codegen_name) ra_cand(&rc, f->lambda->func.self_codegen_name)->ok = false;
    }
    ra_body(&rc, f->body, f->body_count, 0);
    for (int i = 0; i < rc.n; i++)
        if (rc.c[i].addr) hmap_put(&g_addr_taken, rc.c[i].name, strlen(rc.c[i].name))->val = 1;
    g_addr_known = true;
    /* Most used first, each into the first register whose locals' ranges
     * it does not meet; then the callee-saved registers whose locals are used
     * too little to pay for saving one are left unused. Registers 0..NSAVED
     * are SAVED_REGS, the rest %xmm8 on. */
    enum { NREG = NSAVED + 8 };
    RegCand **taken[NREG] = { 0 };
    int ntaken[NREG] = { 0 }, captaken[NREG] = { 0 };
    int64_t wsum[NREG] = { 0 };
    RegCand **order = xcalloc((size_t)(rc.n ? rc.n : 1), sizeof(RegCand *));
    int norder = 0;
    for (int i = 0; i < rc.n; i++)
        if (rc.c[i].bound && rc.c[i].ok && !g_debug) order[norder++] = &rc.c[i];
    qsort(order, (size_t)norder, sizeof *order, ra_heavier);
    for (int i = 0; i < norder; i++) {
        RegCand *best = order[i];
        if (best->is_float && ra_crosses_call(&rc, best)) continue;
        for (int r = best->is_float ? NSAVED : 0; r < (best->is_float ? NREG : NSAVED); r++) {
            bool meets = false;
            for (int k = 0; k < ntaken[r] && !meets; k++)
                meets = best->def <= taken[r][k]->last && taken[r][k]->def <= best->last;
            if (meets) continue;
            DA_APPEND(taken[r], ntaken[r], captaken[r], best);
            wsum[r] += best->weight;
            break;
        }
    }
    for (int r = NSAVED; r < NREG; r++) {
        for (int k = 0; k < ntaken[r]; k++)
            hmap_put(&g_reg_locals, taken[r][k]->name, strlen(taken[r][k]->name))->val = REG_XMM + 8 + (r - NSAVED);
        free(taken[r]);
    }
    g_nsaved = 0;
    for (int r = 0; r < NSAVED; r++) {
        if (ntaken[r] && wsum[r] >= REG_MIN_WEIGHT) {
            for (int k = 0; k < ntaken[r]; k++)
                hmap_put(&g_reg_locals, taken[r][k]->name, strlen(taken[r][k]->name))->val = SAVED_REGS[r];
            g_save_reg[g_nsaved] = SAVED_REGS[r];
            g_save_slot[g_nsaved++] = slot_alloc(8, 8);
        }
        free(taken[r]);
    }
    free(order);
    free(rc.c);
    free(rc.calls);
    hmap_free(&rc.idx);
}

static SrcLoc g_fn_def;             /* under -g: where the function is defined */

static void begin_function(void) {
    g_fn_serial++;
    g_fn_def = (SrcLoc){ 0 };
    g_dbg_nopen = 0;
    hmap_clear(&g_locals);
    hmap_clear(&g_reg_locals);
    hmap_clear(&g_addr_taken);
    g_addr_known = false;
    g_nsaved = 0;
    g_frame = 0;
    g_spill_n = g_spill_depth = 0;
    g_hold_n = 0;
    g_hidden_ret = 0;
    g_ret_label = new_label();
    g_guards_suppressed = g_overflow_checked = false;
    g_defer = NULL;
    g_loop = NULL;
    g_loc_file = g_loc_line = 0;
    code_reset(&g_fnbody);
    code_reset(&g_cold);
    g_cur = &g_fnbody;
    g_unreached = NULL;
}

/* The function into the text: prologue, body, epilogue, then the cold
 * failure paths, under one unwind entry. Returns the label of its end. */
static int end_function(const char *sym, bool global) {
    Code *o = g_cur = &g_text;
    int s = asm_sym(sym);
    if (global) asm_sym_global(s);
    x_align(o, 16);
    x_func(o, s);
    /* The prologue is the definition's line, so a debugger's breakpoint on
     * the function goes past it, to the body's first line. */
    if (g_debug && g_fn_def.filename && g_fn_def.line > 0)
        x_loc_prologue(o, file_id(g_fn_def.filename), g_fn_def.line);
    else if (g_debug && g_file_count > 0)
        x_loc(o, 1, 0);         /* no FC source: a wrapper, a helper, the C entry */
    x_cfi(o, CFI_START);
    x_op0(o, OP_PUSH_RBP);
    x_cfi(o, CFI_PUSHED);
    movq(R(RSP), R(RBP));
    x_cfi(o, CFI_FRAME);
    int64_t frame = align_up(g_frame, 16);
    if (frame) subq(IMM(frame), R(RSP));
    for (int i = 0; i < g_nsaved; i++) {
        movq(R(g_save_reg[i]), fp(g_save_slot[i]));
        x_cfi_saved(o, g_save_reg[i], g_save_slot[i] - 16);     /* the CFA is %rbp + 16 */
    }
    x_drop_final_jmp(&g_fnbody, g_ret_label);
    if (g_debug) x_prologue_end(&g_fnbody);
    code_append(o, &g_fnbody);
    label(g_ret_label);
    restore_saved();
    leave();
    x_cfi(o, CFI_LEFT);
    x_op0(o, OP_RET);
    x_cfi(o, CFI_RESTORE);
    code_append(o, &g_cold);
    int end = new_label();
    x_label(o, end);
    x_cfi(o, CFI_END);
    x_func_end(o, s);
    g_cur = NULL;
    return end;
}

/* ---- Backtraces ----
 * Under --backtraces each FC function gets an entry in a table: its code's
 * range, its name in a frame (NULL for one left out, an extern's wrapper)
 * and where it is defined. A failure calls fc_dump_backtrace before it
 * aborts; that walks the stack with the C library's backtrace(), which
 * unwinds through the functions' .eh_frame entries, names each return
 * address by the entry whose range holds it, and stops at main. A frame no
 * entry holds (the C library's, a shim function's) is printed as
 * backtrace_symbols() names it. The output is the C backend's. */

typedef struct { int sym, end; const char *name; SrcLoc def; } TraceEntry;
static TraceEntry *g_traces;
static int g_ntraces, g_traces_cap;

static void trace_add(const char *sym, int end, const char *name, SrcLoc def) {
    TraceEntry t = { asm_sym(sym), end, name, def };
    DA_APPEND(g_traces, g_ntraces, g_traces_cap, t);
}

/* The table, { start, end, name, file, line } per function, and the helper
 * that prints a backtrace from it. */
static void emit_backtrace_helper(void) {
    enum { ENTRY = 40, NFRAMES = 64 };
    int tab = new_label();
    d_align(ASM_RELRO, 8);
    d_def(ASM_RELRO, tab);
    for (int i = 0; i < g_ntraces; i++) {
        TraceEntry *t = &g_traces[i];
        d_addr(ASM_RELRO, t->sym, 0);
        d_addr(ASM_RELRO, t->end, 0);
        if (t->name) d_addr(ASM_RELRO, cstr_label(t->name), 0);
        else d_zero(ASM_RELRO, 8);
        d_addr(ASM_RELRO, cstr_label(t->def.filename ? t->def.filename : "<unknown>"), 0);
        d_int(ASM_RELRO, (uint64_t)(t->def.line > 0 ? t->def.line : 0), 8);
    }
    if (g_ntraces == 0) d_zero(ASM_RELRO, 8);

    begin_function();
    int32_t frames = slot_alloc(8 * NFRAMES, 16);
    int32_t n = slot_alloc(8, 8), i = slot_alloc(8, 8), printed = slot_alloc(8, 8), ent = slot_alloc(8, 8);
    int ltop = new_label(), lsearch = new_label(), lnext = new_label();
    int lunknown = new_label(), lfound = new_label(), lcont = new_label();
    leaq(fp(frames), R(RDI));
    movl(IMM(NFRAMES), R(RSI));
    call_plt("backtrace");
    movslq(R(RAX), R(RAX));
    movq(R(RAX), fp(n));
    cmpq(IMM(2), R(RAX));
    jcc(CC_L, g_ret_label);
    leaq(RIPREL(cstr_label("backtrace:\n"), 0), R(RDI));
    movq(GOTREL(asm_sym("stderr")), R(RSI));
    movq(M(RSI, 0), R(RSI));
    call_plt("fputs");
    movq(IMM(0), fp(printed));
    movq(IMM(1), fp(i));            /* frame 0 is this function */
    label(ltop);
    movq(fp(i), R(RAX));
    cmpq(fp(n), R(RAX));
    jcc(CC_GE, g_ret_label);
    /* The entry holding the return address less one: the call. */
    movq(MI(RBP, RAX, 8, frames), R(RDX));
    subq(IMM(1), R(RDX));
    leaq(RIPREL(tab, 0), R(RSI));
    mov_imm_to(g_ntraces, RCX);
    label(lsearch);
    testq(R(RCX), R(RCX));
    jcc(CC_E, lunknown);
    cmpq(M(RSI, 0), R(RDX));
    jcc(CC_B, lnext);
    cmpq(M(RSI, 8), R(RDX));
    jcc(CC_B, lfound);
    label(lnext);
    addq(IMM(ENTRY), R(RSI));
    subq(IMM(1), R(RCX));
    jmp(lsearch);
    label(lunknown);
    int lnamed = new_label(), lprint = new_label();
    movq(fp(i), R(RAX));
    leaq(MI(RBP, RAX, 8, frames), R(RDI));
    movl(IMM(1), R(RSI));
    call_plt("backtrace_symbols");
    testq(R(RAX), R(RAX));
    jcc(CC_NE, lnamed);
    movq(fp(i), R(RAX));            /* out of memory: the address alone */
    movq(MI(RBP, RAX, 8, frames), R(RCX));
    leaq(RIPREL(cstr_label("  #%d %p\n"), 0), R(RSI));
    jmp(lprint);
    label(lnamed);
    movq(M(RAX, 0), R(RCX));
    leaq(RIPREL(cstr_label("  #%d %s\n"), 0), R(RSI));
    label(lprint);
    movq(GOTREL(asm_sym("stderr")), R(RDI));
    movq(M(RDI, 0), R(RDI));
    movq(fp(printed), R(RDX));
    xorl(R(RAX), R(RAX));
    call_plt("fprintf");
    incq(fp(printed));
    jmp(lcont);
    label(lfound);
    cmpq(IMM(0), M(RSI, 16));
    jcc(CC_E, lcont);               /* a frame left out */
    movq(R(RSI), fp(ent));
    movq(GOTREL(asm_sym("stderr")), R(RDI));
    movq(M(RDI, 0), R(RDI));
    leaq(RIPREL(cstr_label("  #%d %-24s defined at %s:%d\n"), 0), R(RSI));
    movq(fp(printed), R(RDX));
    movq(fp(ent), R(RAX));
    movq(M(RAX, 16), R(RCX));
    movq(M(RAX, 24), R(R8));
    movq(M(RAX, 32), R(R9));
    xorl(R(RAX), R(RAX));
    call_plt("fprintf");
    incq(fp(printed));
    movq(fp(ent), R(RAX));          /* main is the last frame shown */
    leaq(RIPREL(cstr_label("main"), 0), R(RCX));
    cmpq(R(RCX), M(RAX, 16));
    jcc(CC_E, g_ret_label);
    label(lcont);
    incq(fp(i));
    jmp(ltop);
    end_function(BACKTRACE_SYM, false);
}

/* fc_put_msg(head, p, n): a failed assert's head, then its message's n bytes
 * (NULs included) and a newline to stderr, as the emitted C's helper of that
 * name. */
static void emit_put_msg_helper(void) {
    begin_function();
    int32_t p = slot_alloc(8, 8), n = slot_alloc(8, 8), i = slot_alloc(8, 8);
    movq(R(RSI), fp(p));
    movq(R(RDX), fp(n));
    movq(R(RDI), R(RDX));
    movq(GOTREL(asm_sym("stderr")), R(RDI));
    movq(M(RDI, 0), R(RDI));
    leaq(RIPREL(cstr_label("%s"), 0), R(RSI));
    xorl(R(RAX), R(RAX));
    call_plt("fprintf");
    movq(IMM(0), fp(i));
    int ltop = new_label(), ldone = new_label();
    label(ltop);
    movq(fp(i), R(RCX));
    cmpq(fp(n), R(RCX));
    jcc(CC_GE, ldone);
    movq(fp(p), R(RAX));
    movzbl(MI(RAX, RCX, 1, 0), R(RDX));
    movq(GOTREL(asm_sym("stderr")), R(RDI));
    movq(M(RDI, 0), R(RDI));
    leaq(RIPREL(cstr_label("%c"), 0), R(RSI));
    xorl(R(RAX), R(RAX));
    call_plt("fprintf");
    incq(fp(i));
    jmp(ltop);
    label(ldone);
    movq(GOTREL(asm_sym("stderr")), R(RDI));
    movq(M(RDI, 0), R(RDI));
    leaq(RIPREL(cstr_label("\n"), 0), R(RSI));
    xorl(R(RAX), R(RAX));
    call_plt("fprintf");
    end_function(PUT_MSG_SYM, false);
}

static bool body_escapes(Expr **body, int n) {
    for (int i = 0; i < n; i++) if (frame_escapes(body[i])) return true;
    return false;
}

static void emit_function(FnSpec *f) {
    begin_function();
    if (g_debug) {
        g_fn_def = f->def;
        int root = dbg_function(asm_sym(f->sym),
                                f->dbg_name ? f->dbg_name : f->disp ? f->disp : f->sym,
                                dbg_type_of(f->is_main ? type_int32() : f->ret),
                                f->def.filename ? file_id(f->def.filename) : 0, f->def.line);
        DA_APPEND(g_dbg_open, g_dbg_nopen, g_dbg_capopen, root);
    }
    g_fn_ret = f->is_main ? type_int32() : conc(f->ret);
    g_fn_is_main = f->is_main;
    g_tco_ok = !f->is_main && !body_escapes(f->body, f->body_count);
    assign_registers(f);

    Abi ra = abi_classify(g_fn_ret);
    int ni = 0, ns = 0;
    int64_t stack = 16;
    if (ra.n == -1) {
        g_hidden_ret = slot_alloc(8, 8);
        movq(R(RDI), fp(g_hidden_ret));
        ni = 1;
    }
    for (int i = 0; i < f->nparams; i++) {
        Param *p = &f->params[i];
        const char *name = p->codegen_name ? p->codegen_name : p->name;
        Type *pt = conc(p->type);
        Abi a = abi_classify(pt);
        if (a.n == 0) { local_bind(name, slot_alloc(8, 8)); continue; }
        if (a.n > 0) {
            int ci = 0, cS = 0;
            for (int k = 0; k < a.n; k++) { if (a.cls[k] == 'I') ci++; else cS++; }
            if (ni + ci <= 6 && ns + cS <= 8) {
                Opnd home = local_home(name, pt);
                ValKind vk = val_kind(pt);
                if (vk == VK_INT && home.kind == OPND_REG) {
                    movq(R(IREG[ni++]), home);
                    normalize_reg(pt, (Reg)home.base);  /* the caller need not have */
                }
                else if (vk == VK_INT) movq(R(IREG[ni++]), home);
                else if (vk == VK_FLOAT && home.kind == OPND_XMM) movaps(X(ns++), home);
                else if (vk == VK_FLOAT) movq(X(ns++), home);
                else
                    for (int k = 0; k < a.n; k++) {
                        if (a.cls[k] == 'I') movq(R(IREG[ni++]), fp(home.disp + 8 * k));
                        else movq(X(ns++), fp(home.disp + 8 * k));
                    }
                continue;
            }
        }
        int64_t al = ty_align(pt);
        if (al < 8) al = 8;
        stack = align_up(stack, al);
        Opnd home;
        bool reg = local_find(name, &home);
        if (reg && home.kind == OPND_REG) load_int_to(pt, M(RBP, stack), (Reg)home.base);
        else if (reg && home.kind == OPND_XMM) (is_f32(pt) ? movss(M(RBP, stack), home) : movsd(M(RBP, stack), home));
        else local_bind(name, (int32_t)stack);
        stack += align_up(ty_size(pt), 8);
    }
    int32_t ctx_slot = 0;
    /* Only a lambda's captures are read through the context. */
    if (f->has_ctx && f->lambda && f->lambda->func.capture_count > 0) {
        ctx_slot = slot_alloc(8, 8);
        if (ni < 6) movq(R(IREG[ni++]), fp(ctx_slot));
        else {
            movq(M(RBP, stack), R(RAX));
            movq(R(RAX), fp(ctx_slot));
        }
    }
    if (f->lambda && f->lambda->func.capture_count > 0) {
        Expr *lam = f->lambda;
        int n = lam->func.capture_count;
        int64_t *offs = xcalloc((size_t)n, sizeof(int64_t));
        ctx_layout(lam, offs, NULL);
        for (int i = 0; i < n; i++) {
            Capture *c = &lam->func.captures[i];
            Type *ct = conc(c->type);
            Opnd home = local_home(c->codegen_name, ct);
            movq(fp(ctx_slot), R(RDX));
            if (val_kind(ct) == VK_AGG) copy_mem(RBP, home.disp, RDX, offs[i], ty_size(ct));
            else {
                load_val(ct, M(RDX, offs[i]));
                store_at(ct, home);
            }
        }
        free(offs);
    }
    for (int i = 0; g_debug && i < f->nparams; i++) {
        Param *p = &f->params[i];
        dbg_param(p->name, p->codegen_name ? p->codegen_name : p->name, conc(p->type), p->loc);
    }
    for (int i = 0; g_debug && f->lambda && i < f->lambda->func.capture_count; i++) {
        Capture *c = &f->lambda->func.captures[i];
        dbg_param(c->name, c->codegen_name, conc(c->type), f->def);
    }
    if (f->lambda && f->lambda->func.self_codegen_name && f->lambda->func.self_referenced) {
        int32_t s = slot_alloc(16, 8);
        local_bind(f->lambda->func.self_codegen_name, s);
        leaq(RIPREL(asm_sym(f->sym), 0), R(RAX));
        movq(R(RAX), fp(s));
        if (f->lambda->func.capture_count > 0) {
            movq(fp(ctx_slot), R(RAX));
            movq(R(RAX), fp(s + 8));
        } else {
            movq(IMM(0), fp(s + 8));
        }
    }

    g_self = f;
    g_self_label = new_label();
    g_self_sp = f->self_tail ? stack_save(f->body, f->body_count) : 0;
    if (f->self_tail) label(g_self_label);
    defer_push(false);
    bool done = gen_stmts(f->body, f->body_count, TAIL_RETURN);
    if (!done) emit_scope_defers(g_defer);
    defer_pop();
    if (f->is_main && !done) xorl(R(RAX), R(RAX));
    int end = end_function(f->sym, f->global);
    if (g_backtraces) trace_add(f->sym, end, f->disp, f->def);
}

/* ---- Lifted lambdas, instances, wrappers and trampolines ---- */

typedef struct { Expr **items; int count, cap; } ExprList;

static void collect_lambdas(Expr *e, void *ctx) {
    if (!e) return;
    ExprList *l = ctx;
    if (e->kind == EXPR_FUNC && e->func.lifted_name) {
        for (int i = 0; i < l->count; i++) if (l->items[i] == e) return;
        DA_APPEND(l->items, l->count, l->cap, e);
    }
    expr_for_each_child(e, collect_lambdas, ctx);
}

static void emit_lambda(Expr *lam) {
    FnSpec f = { 0 };
    f.sym = lambda_c_name(lam);
    f.params = lam->func.params;
    f.nparams = lam->func.param_count;
    f.ret = lam->type->func.return_type;
    f.has_ctx = true;
    f.body = lam->func.body;
    f.body_count = lam->func.body_count;
    f.self_tail = lam->func.has_self_tail;
    f.lambda = lam;
    f.disp = "<lambda>";
    f.def = lam->loc;
    emit_function(&f);
}

/* Trampolines: an FC function with no context argument, for C. */
typedef struct { const char *sym; Type *ft; } Tramp;
static Tramp *g_tramps;
static int g_tramp_n, g_tramp_cap;

static const char *ctramp_sym(const char *fn_sym, Type *ft) {
    const char *name = arena_sprintf(g_arena, "fc_ctramp_%s", fn_sym);
    for (int i = 0; i < g_tramp_n; i++) if (strcmp(g_tramps[i].sym, fn_sym) == 0) return name;
    Tramp t = { fn_sym, ft };
    DA_APPEND(g_tramps, g_tramp_n, g_tramp_cap, t);
    return name;
}

static void emit_trampoline(Tramp *t) {
    Type *ft = conc(t->ft);
    int ni = 0, ns = 0;
    int64_t stack = 0;      /* bytes of arguments passed on the stack */
    Abi ra = abi_classify(ft->func.return_type);
    if (ra.n == -1) ni = 1;
    for (int i = 0; i < ft->func.param_count; i++) {
        Type *pt = ft->func.param_types[i];
        Abi a = abi_classify(pt);
        if (a.n == 0) continue;
        int ci = 0, cS = 0;
        for (int k = 0; k < a.n; k++) { if (a.cls[k] == 'I') ci++; else cS++; }
        if (a.n > 0 && ni + ci <= 6 && ns + cS <= 8) { ni += ci; ns += cS; continue; }
        int64_t al = ty_align(pt);
        stack = align_up(stack, al < 8 ? 8 : al) + align_up(ty_size(pt), 8);
    }
    int name = asm_sym(arena_sprintf(g_arena, "fc_ctramp_%s", t->sym));
    g_cur = &g_text;
    x_align(g_cur, 16);
    x_func(g_cur, name);
    if (g_debug && g_file_count > 0) x_loc(g_cur, 1, 0);
    if (ni < 6) {
        /* The context's register is free: the other arguments stay put. */
        xorl(R(IREG[ni]), R(IREG[ni]));
        jmp_sym(t->sym);
    } else {
        /* The context follows the stack arguments, which take a copy. */
        x_cfi(g_cur, CFI_START);
        x_op0(g_cur, OP_PUSH_RBP);
        x_cfi(g_cur, CFI_PUSHED);
        movq(R(RSP), R(RBP));
        x_cfi(g_cur, CFI_FRAME);
        subq(IMM(align_up(stack + 8, 16)), R(RSP));
        for (int64_t i = 0; i < stack; i += 8) {
            movq(M(RBP, 16 + i), R(R11));
            movq(R(R11), M(RSP, i));
        }
        movq(IMM(0), M(RSP, stack));
        call_sym(t->sym);
        leave();
        x_cfi(g_cur, CFI_LEFT);
        x_op0(g_cur, OP_RET);
        x_cfi(g_cur, CFI_END);
    }
    x_func_end(g_cur, name);
    g_cur = NULL;
}

/* Extern wrappers: an extern as an FC function value. */
static const Symbol **g_cwraps;
static int g_cwrap_n, g_cwrap_cap;

static const char *cwrap_sym(const Decl *ext) {
    const char *name = arena_sprintf(g_arena, "fc_cwrap_%s", ext->ext.name);
    for (int i = 0; i < g_cwrap_n; i++) if (g_cwraps[i]->decl == ext) return name;
    /* find its symbol */
    Symbol *found = NULL;
    for (int i = 0; i < g_symtab->count && !found; i++)
        if (g_symtab->symbols[i].decl == ext) found = &g_symtab->symbols[i];
    if (!found) {
        Symbol *s = arena_alloc(g_arena, sizeof(Symbol));
        memset(s, 0, sizeof *s);
        s->name = ext->ext.name;
        s->kind = DECL_EXTERN;
        s->decl = (Decl *)ext;
        s->type = ext->ext.type;
        found = s;
    }
    DA_APPEND(g_cwraps, g_cwrap_n, g_cwrap_cap, found);
    return name;
}

static void emit_cwrap(const Symbol *sym) {
    const Decl *d = sym->decl;
    Type *ft = d->ext.type;
    int n = ft->func.param_count;
    Param *params = arena_alloc(g_arena, sizeof(Param) * (size_t)(n > 0 ? n : 1));
    Expr **args = arena_alloc(g_arena, sizeof(Expr *) * (size_t)(n > 0 ? n : 1));
    for (int i = 0; i < n; i++) {
        memset(&params[i], 0, sizeof params[i]);
        params[i].name = params[i].codegen_name = arena_sprintf(g_arena, "_p%d", i);
        params[i].type = ft->func.param_types[i];
        Expr *a = arena_alloc(g_arena, sizeof(Expr));
        memset(a, 0, sizeof *a);
        a->kind = EXPR_IDENT;
        a->loc = d->loc;
        a->type = params[i].type;
        a->ident.name = a->ident.codegen_name = params[i].codegen_name;
        a->ident.is_local = true;
        args[i] = a;
    }
    Expr *callee = arena_alloc(g_arena, sizeof(Expr));
    memset(callee, 0, sizeof *callee);
    callee->kind = EXPR_IDENT;
    callee->loc = d->loc;
    callee->type = ft;
    callee->ident.name = callee->ident.codegen_name = d->ext.name;
    callee->ident.resolved_sym = (Symbol *)sym;
    Expr *call = arena_alloc(g_arena, sizeof(Expr));
    memset(call, 0, sizeof *call);
    call->kind = EXPR_CALL;
    call->loc = d->loc;
    call->type = ft->func.return_type;
    call->call.func = callee;
    call->call.args = args;
    call->call.arg_count = n;
    call->call.is_extern_call = true;
    call->call.resolved_callee = (Symbol *)sym;
    Expr **body = arena_alloc(g_arena, sizeof(Expr *));
    body[0] = call;
    FnSpec f = { 0 };
    f.sym = arena_sprintf(g_arena, "fc_cwrap_%s", d->ext.name);
    f.params = params;
    f.nparams = n;
    f.ret = ft->func.return_type;
    f.has_ctx = true;
    f.body = body;
    f.body_count = 1;
    emit_function(&f);
}

/* ================================================================
 * Equality helpers: bool fc_xeq_<T>(const T *a, const T *b)
 * ================================================================ */

typedef struct { const char *name; Type *type; } EqHelper;
static EqHelper *g_eqs;
static int g_eq_n, g_eq_cap;

static EqHelper *g_hashes;      /* the hash functions, by the same key */
static int g_hash_n, g_hash_cap;
static bool g_need_hash_bytes;

static EqHelper *g_cmps;        /* the order functions, too */
static int g_cmp_n, g_cmp_cap;

/* The name of the helper for type t in `list`, added if it is new. */
static const char *type_helper(Type *t, const char *prefix, EqHelper **list, int *n, int *cap) {
    t = conc(t);
    Type nc = *t;
    nc.is_const = false;
    char *m = mangle_type_name(&nc);
    const char *name = arena_sprintf(g_arena, "%s%s", prefix, m);
    free(m);
    for (int i = 0; i < *n; i++) if (strcmp((*list)[i].name, name) == 0) return name;
    Type *copy = arena_alloc(g_arena, sizeof(Type));
    *copy = nc;
    EqHelper h = { name, copy };
    DA_APPEND(*list, *n, *cap, h);
    return name;
}

static const char *eq_helper(Type *t) {
    return type_helper(t, "fc_xeq_", &g_eqs, &g_eq_n, &g_eq_cap);
}

static const char *hash_helper(Type *t) {
    return type_helper(t, "fc_xhash_", &g_hashes, &g_hash_n, &g_hash_cap);
}

static const char *cmp_helper(Type *t) {
    return type_helper(t, "fc_xcmp_", &g_cmps, &g_cmp_n, &g_cmp_cap);
}

/* Compare the values of type t at aoff(*A) and boff(*B), where the frame
 * slots -8 and -16 hold the base pointers A and B; jump to lfalse when they
 * differ. */
static void eq_cmp(Type *t, int64_t off, int lfalse) {
    t = conc(t);
    Opnd am = M(RAX, off), bm = M(RCX, off);
    switch (val_kind(t)) {
    case VK_VOID: return;
    case VK_INT:
        movq(M(RBP, -16), R(RCX));
        movq(M(RBP, -8), R(RAX));
        load_int(t, bm);
        movq(R(RAX), R(RDX));
        movq(M(RBP, -8), R(RAX));
        load_int(t, am);
        cmpq(R(RDX), R(RAX));
        jcc(CC_NE, lfalse);
        return;
    case VK_FLOAT: {
        bool f = is_f32(t);
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        (f ? movss(am, X(0)) : movsd(am, X(0)));
        (f ? ucomiss(bm, X(0)) : ucomisd(bm, X(0)));
        jcc(CC_NE, lfalse);
        jcc(CC_P, lfalse);
        return;
    }
    case VK_AGG:
        break;
    }
    movq(M(RBP, -8), R(RDI));
    movq(M(RBP, -16), R(RSI));
    if (off) { addq(IMM(off), R(RDI)); addq(IMM(off), R(RSI)); }
    call_sym(eq_helper(t));
    testb(R(RAX), R(RAX));
    jcc(CC_E, lfalse);
}

/* memcmp of n bytes at off(A) and off(B); jumps to lfalse if they differ. */
static void eq_memcmp_bytes(int64_t off, int64_t n, int lfalse) {
    if (n <= 0) return;
    movq(M(RBP, -8), R(RDI));
    movq(M(RBP, -16), R(RSI));
    if (off) { addq(IMM(off), R(RDI)); addq(IMM(off), R(RSI)); }
    movq(IMM(n), R(RDX));
    call_c("memcmp");
    testl(R(RAX), R(RAX));
    jcc(CC_NE, lfalse);
}

static bool plain_bytes_eq(Type *elem) {
    elem = conc(elem);
    return !needs_eq_func(elem) && !type_is_float(elem);
}

/* Elementwise comparison of `count` elements (count in slot -24, or a
 * constant when count_slot is 0) of type elem starting at off(A)/off(B), each
 * by `part`: eq_cmp or cmp_part, which jumps to ldiffer when it settles the
 * whole. */
static void compare_elements(Type *elem, int64_t off, int64_t count, bool count_in_slot,
                             void (*part)(Type *, int64_t, int), int ldiffer) {
    int64_t es = ty_size(elem);
    int ltop = new_label(), ldone = new_label();
    /* save the bases, advance per element */
    movq(M(RBP, -8), R(RAX));
    movq(R(RAX), M(RBP, -40));
    movq(M(RBP, -16), R(RAX));
    movq(R(RAX), M(RBP, -48));
    if (off) { addq(IMM(off), M(RBP, -8)); addq(IMM(off), M(RBP, -16)); }
    movq(IMM(0), M(RBP, -32));
    label(ltop);
    movq(M(RBP, -32), R(RAX));
    if (count_in_slot) cmpq(M(RBP, -24), R(RAX));
    else cmpq(IMM(count), R(RAX));
    jcc(CC_GE, ldone);
    part(elem, 0, ldiffer);
    addq(IMM(es), M(RBP, -8));
    addq(IMM(es), M(RBP, -16));
    incq(M(RBP, -32));
    jmp(ltop);
    label(ldone);
    movq(M(RBP, -40), R(RAX));
    movq(R(RAX), M(RBP, -8));
    movq(M(RBP, -48), R(RAX));
    movq(R(RAX), M(RBP, -16));
}

static void emit_eq_helper(EqHelper *h) {
    Type *t = conc(h->type);
    begin_function();
    g_frame = 48;
    int ltrue = new_label(), lfalse = new_label();
    movq(R(RDI), M(RBP, -8));
    movq(R(RSI), M(RBP, -16));
    switch (t->kind) {
    case TYPE_STRUCT: {
        Layout *L = agg_layout(t);
        if (t->struc.is_c_union) { eq_memcmp_bytes(0, L->size, lfalse); break; }
        for (int i = 0; i < L->n; i++) {
            Type *ft = conc(L->ftype[i]);
            if (ft->kind == TYPE_FIXED_ARRAY) {
                Type *elem = conc(ft->fixed_array.elem);
                if (plain_bytes_eq(elem)) eq_memcmp_bytes(L->off[i], ty_size(ft), lfalse);
                else compare_elements(elem, L->off[i], fixarr_size(ft), false, eq_cmp, lfalse);
            } else if (L->ext && L->ext[i].special) {
                movq(M(RBP, -16), R(RDX));
                load_ext_field(ft, &L->ext[i], RDX, 0, L->off[i]);
                movq(R(RAX), R(RSI));
                movq(M(RBP, -8), R(RDX));
                load_ext_field(ft, &L->ext[i], RDX, 0, L->off[i]);
                cmpq(R(RSI), R(RAX));
                jcc(CC_NE, lfalse);
            } else {
                eq_cmp(ft, L->off[i], lfalse);
            }
        }
        break;
    }
    case TYPE_UNION: {
        Layout *L = agg_layout(t);
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        movl(M(RAX, 0), R(RDX));
        cmpl(M(RCX, 0), R(RDX));
        jcc(CC_NE, lfalse);
        for (int i = 0; i < L->n; i++) {
            if (!L->ftype[i]) continue;
            int lnext = new_label();
            movq(M(RBP, -8), R(RAX));
            cmpl(IMM(i), M(RAX, 0));
            jcc(CC_NE, lnext);
            eq_cmp(L->ftype[i], L->payload_off, lfalse);
            jmp(ltrue);
            label(lnext);
        }
        break;
    }
    case TYPE_SLICE: {
        Type *elem = conc(t->slice.elem);
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        if (g_len_repr < 64) {
            load_len_to(M(RAX, 8), RDX);
            load_len_to(M(RCX, 8), R8);
            cmpq(R(R8), R(RDX));
        } else {
            movq(M(RAX, 8), R(RDX));
            cmpq(M(RCX, 8), R(RDX));
        }
        jcc(CC_NE, lfalse);
        testq(R(RDX), R(RDX));
        jcc(CC_E, ltrue);
        if (plain_bytes_eq(elem)) {
            movq(M(RAX, 0), R(RDI));
            movq(M(RCX, 0), R(RSI));
            int64_t es = ty_size(elem);
            scale_reg(es, RDX);
            call_c("memcmp");
            testl(R(RAX), R(RAX));
            jcc(CC_NE, lfalse);
        } else {
            movq(R(RDX), M(RBP, -24));
            movq(M(RAX, 0), R(RAX));
            movq(R(RAX), M(RBP, -8));
            movq(M(RCX, 0), R(RCX));
            movq(R(RCX), M(RBP, -16));
            compare_elements(elem, 0, 0, true, eq_cmp, lfalse);
        }
        break;
    }
    case TYPE_OPTION: {
        int64_t is = ty_size(t->option.inner);
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        movzbl(M(RAX, is), R(RDX));
        cmpb(M(RCX, is), R(RDX));
        jcc(CC_NE, lfalse);
        testb(R(RDX), R(RDX));
        jcc(CC_E, ltrue);
        eq_cmp(t->option.inner, 0, lfalse);
        break;
    }
    case TYPE_RESULT: {
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        int32_t code = result_err_off(t);
        movl(M(RAX, code), R(RDX));
        cmpl(M(RCX, code), R(RDX));
        jcc(CC_NE, lfalse);
        Type *in = conc(t->result.inner);
        if (in && in->kind != TYPE_VOID) {
            testl(R(RDX), R(RDX));
            jcc(CC_NE, ltrue);
            eq_cmp(in, 0, lfalse);
        }
        break;
    }
    case TYPE_FUNC:
        eq_memcmp_bytes(0, 16, lfalse);
        break;
    default:
        internal_error((SrcLoc){0}, "no equality for type %s", type_name(t));
        break;
    }
    label(ltrue);
    movl(IMM(1), R(RAX));
    jmp(g_ret_label);
    label(lfalse);
    xorl(R(RAX), R(RAX));
    end_function(h->name, false);
}

/* ---- Order ----
 * What codegen.c's emit_cmp_func computes: int fc_xcmp_<T>(const T *a, const T
 * *b), -1 before, 0 equal, 1 after, 2 none of these. The frame is that of an
 * equality helper, with the lengths of two slices at -56 and -64. */

/* From the flags of comparing a with b, when they differ: -1 or 1 in %rax, and
 * on to lret. */
static void cmp_decide(bool sgn, int lret) {
    setcc(sgn ? CC_G : CC_A, R(RAX));
    movzbl(R(RAX), R(RAX));
    leaq(MI(RAX, RAX, 1, -1), R(RAX));
    jmp(lret);
}

/* The order of the parts of type t at `off`: on to lret with it, unless they
 * are equal. */
static void cmp_part(Type *t, int64_t off, int lret) {
    t = conc(t);
    int lsame = new_label();
    if (!needs_cmp_func(t) && val_kind(t) == VK_INT) {
        movq(M(RBP, -16), R(RAX));
        load_int(t, M(RAX, off));
        movq(R(RAX), R(RDX));
        movq(M(RBP, -8), R(RAX));
        load_int(t, M(RAX, off));
        cmpq(R(RDX), R(RAX));
        jcc(CC_E, lsame);
        cmp_decide(int_signed(t), lret);
    } else if (val_kind(t) == VK_FLOAT) {
        bool f = is_f32(t);
        int lnan = new_label();
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        (f ? movss(M(RAX, off), X(0)) : movsd(M(RAX, off), X(0)));
        (f ? ucomiss(M(RCX, off), X(0)) : ucomisd(M(RCX, off), X(0)));
        jcc(CC_P, lnan);
        jcc(CC_E, lsame);
        cmp_decide(false, lret);
        label(lnan);
        movl(IMM(2), R(RAX));
        jmp(lret);
    } else {
        movq(M(RBP, -8), R(RDI));
        movq(M(RBP, -16), R(RSI));
        if (off) { addq(IMM(off), R(RDI)); addq(IMM(off), R(RSI)); }
        call_sym(cmp_helper(t));
        testl(R(RAX), R(RAX));
        jcc(CC_NE, lret);
    }
    label(lsame);
}

/* The same for a field that x describes. */
static void cmp_ext_field(Type *ft, ExtField *x, int64_t off, int lret) {
    int lsame = new_label();
    movq(M(RBP, -16), R(RDX));
    load_ext_field(ft, x, RDX, 0, off);
    movq(R(RAX), R(RSI));
    movq(M(RBP, -8), R(RDX));
    load_ext_field(ft, x, RDX, 0, off);
    cmpq(R(RSI), R(RAX));
    jcc(CC_E, lsame);
    cmp_decide(int_signed(ft), lret);
    label(lsame);
}

static void emit_cmp_helper(EqHelper *h) {
    Type *t = conc(h->type);
    begin_function();
    g_frame = 64;
    int lret = g_ret_label, lequal = new_label();
    movq(R(RDI), M(RBP, -8));
    movq(R(RSI), M(RBP, -16));
    switch (t->kind) {
    case TYPE_STRUCT: {
        if (t->struc.bits_repr) {
            for (int i = 0; i < t->struc.field_count; i++) {
                int64_t off;
                Type *ft;
                ExtField *x;
                field_info_x(t, t->struc.fields[i].name, &off, &ft, &x);
                cmp_ext_field(ft, x, off, lret);
            }
            /* Bits that no field covers count for ==, so they do here. */
            cmp_part(t->struc.bits_repr, 0, lret);
            break;
        }
        Layout *L = agg_layout(t);
        for (int i = 0; i < L->n; i++) {
            Type *ft = conc(L->ftype[i]);
            if (ft->kind == TYPE_FIXED_ARRAY)
                compare_elements(conc(ft->fixed_array.elem), L->off[i], fixarr_size(ft), false,
                                 cmp_part, lret);
            else if (L->ext && L->ext[i].special)
                cmp_ext_field(ft, &L->ext[i], L->off[i], lret);
            else
                cmp_part(ft, L->off[i], lret);
        }
        break;
    }
    case TYPE_UNION: {
        Layout *L = agg_layout(t);
        int lsame = new_label();
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        movl(M(RAX, 0), R(RDX));
        cmpl(M(RCX, 0), R(RDX));
        jcc(CC_E, lsame);
        cmp_decide(false, lret);
        label(lsame);
        for (int i = 0; i < L->n; i++) {
            if (!L->ftype[i]) continue;
            int lnext = new_label();
            movq(M(RBP, -8), R(RAX));
            cmpl(IMM(i), M(RAX, 0));
            jcc(CC_NE, lnext);
            cmp_part(L->ftype[i], L->payload_off, lret);
            jmp(lequal);
            label(lnext);
        }
        break;
    }
    case TYPE_SLICE: {
        Type *elem = conc(t->slice.elem);
        movq(M(RBP, -8), R(RSI));
        movq(M(RBP, -16), R(RDI));
        load_len_to(M(RSI, 8), RDX);
        load_len_to(M(RDI, 8), RCX);
        movq(R(RDX), M(RBP, -56));
        movq(R(RCX), M(RBP, -64));
        cmpq(R(RCX), R(RDX));
        cmovq(CC_G, R(RCX), R(RDX));        /* the shorter */
        movq(R(RDX), M(RBP, -24));
        movq(M(RSI, 0), R(RAX));
        movq(R(RAX), M(RBP, -8));
        movq(M(RDI, 0), R(RAX));
        movq(R(RAX), M(RBP, -16));
        if (elem->kind == TYPE_UINT8 || elem->kind == TYPE_BOOL) {
            int lsame = new_label();
            movq(M(RBP, -8), R(RDI));
            movq(M(RBP, -16), R(RSI));
            call_c("memcmp");
            cmpl(IMM(0), R(RAX));
            jcc(CC_E, lsame);
            cmp_decide(true, lret);
            label(lsame);
        } else {
            compare_elements(elem, 0, 0, true, cmp_part, lret);
        }
        movq(M(RBP, -56), R(RAX));
        cmpq(M(RBP, -64), R(RAX));
        jcc(CC_E, lequal);
        cmp_decide(true, lret);
        break;
    }
    case TYPE_OPTION: {
        int64_t is = ty_size(t->option.inner);
        int lsame = new_label();
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        movzbl(M(RAX, is), R(RDX));
        cmpb(M(RCX, is), R(RDX));
        jcc(CC_E, lsame);
        cmp_decide(false, lret);
        label(lsame);
        testb(R(RDX), R(RDX));
        jcc(CC_E, lequal);
        cmp_part(t->option.inner, 0, lret);
        break;
    }
    case TYPE_RESULT: {
        /* ok, the zero value, is before every err; those go by their codes. */
        Type *in = conc(t->result.inner);
        int lsame = new_label();
        int32_t code = result_err_off(t);
        movq(M(RBP, -8), R(RAX));
        movq(M(RBP, -16), R(RCX));
        movslq(M(RAX, code), R(RDX));
        movslq(M(RCX, code), R(RCX));
        cmpq(R(RCX), R(RDX));
        jcc(CC_E, lsame);
        movq(IMM(-1), R(RAX));
        testq(R(RDX), R(RDX));
        jcc(CC_E, lret);
        movl(IMM(1), R(RAX));
        testq(R(RCX), R(RCX));
        jcc(CC_E, lret);
        cmpq(R(RCX), R(RDX));
        cmp_decide(true, lret);
        label(lsame);
        testq(R(RDX), R(RDX));
        jcc(CC_NE, lequal);
        if (in->kind != TYPE_VOID) cmp_part(in, 0, lret);
        break;
    }
    default:
        internal_error((SrcLoc){0}, "no order for type %s", type_name(t));
        break;
    }
    label(lequal);
    xorl(R(RAX), R(RAX));
    end_function(h->name, false);
}

/* ---- hash(x) ----
 * What codegen.c's emit_hash_func computes, over the same parts of a value as
 * the equality helpers above. A helper takes the state in %rdi and the value's
 * address in %rsi. Its frame holds the address at -8 and the state at -16. */

/* Mix the word in %rax into the state in %rdx; the new state in %rax. */
static void hash_mix(void) {
    xorq(R(RDX), R(RAX));
    movabsq((int64_t)HASH_MUL, R(RCX));
    imulq(R(RCX), R(RAX));
    movq(R(RAX), R(RDX));
    shrq(IMM(32), R(RDX));
    xorq(R(RDX), R(RAX));
}

/* The float whose bits are in %rax: 0 for either zero. */
static void hash_float_word(Type *t) {
    movq(R(RAX), R(RDX));
    shlq(IMM(is_f32(t) ? 33 : 1), R(RDX));
    cmovq(CC_E, R(RDX), R(RAX));
}

static void hash_mix_state(void) {
    movq(M(RBP, -16), R(RDX));
    hash_mix();
    movq(R(RAX), M(RBP, -16));
}

/* Hash the value of type t at `off` from the address at -8. */
static void hash_part(Type *t, int64_t off) {
    t = conc(t);
    switch (val_kind(t)) {
    case VK_VOID: return;
    case VK_INT:
        movq(M(RBP, -8), R(RAX));
        load_int(t, M(RAX, off));
        hash_mix_state();
        return;
    case VK_FLOAT:
        movq(M(RBP, -8), R(RAX));
        (is_f32(t) ? movl(M(RAX, off), R(RAX)) : movq(M(RAX, off), R(RAX)));
        hash_float_word(t);
        hash_mix_state();
        return;
    case VK_AGG:
        break;
    }
    movq(M(RBP, -16), R(RDI));
    movq(M(RBP, -8), R(RSI));
    if (off) addq(IMM(off), R(RSI));
    call_sym(hash_helper(t));
    movq(R(RAX), M(RBP, -16));
}

/* Hash the bytes at `off`, as many as %rdx holds. */
static void hash_run(int64_t off) {
    movq(M(RBP, -16), R(RDI));
    movq(M(RBP, -8), R(RSI));
    if (off) addq(IMM(off), R(RSI));
    g_need_hash_bytes = true;
    call_sym("fc_xhash_bytes_");
    movq(R(RAX), M(RBP, -16));
}

/* Hash as many elements as -24 holds, from `off` on. */
static void hash_elements(Type *elem, int64_t off) {
    int ltop = new_label(), ldone = new_label();
    movq(M(RBP, -8), R(RAX));
    movq(R(RAX), M(RBP, -32));
    if (off) addq(IMM(off), M(RBP, -8));
    label(ltop);
    cmpq(IMM(0), M(RBP, -24));
    jcc(CC_E, ldone);
    hash_part(elem, 0);
    addq(IMM(ty_size(elem)), M(RBP, -8));
    subq(IMM(1), M(RBP, -24));
    jmp(ltop);
    label(ldone);
    movq(M(RBP, -32), R(RAX));
    movq(R(RAX), M(RBP, -8));
}

static void emit_hash_helper(EqHelper *h) {
    Type *t = conc(h->type);
    begin_function();
    g_frame = 32;
    movq(R(RSI), M(RBP, -8));
    movq(R(RDI), M(RBP, -16));
    switch (t->kind) {
    case TYPE_STRUCT: {
        Layout *L = agg_layout(t);
        if (t->struc.is_c_union) {
            mov_imm_to(L->size, RDX);
            hash_run(0);
            break;
        }
        for (int i = 0; i < L->n; i++) {
            Type *ft = conc(L->ftype[i]);
            if (ft->kind == TYPE_FIXED_ARRAY) {
                if (plain_bytes_eq(ft->fixed_array.elem)) {
                    mov_imm_to(ty_size(ft), RDX);
                    hash_run(L->off[i]);
                } else {
                    mov_imm(fixarr_size(ft));
                    movq(R(RAX), M(RBP, -24));
                    hash_elements(ft->fixed_array.elem, L->off[i]);
                }
            } else if (L->ext && L->ext[i].special) {
                movq(M(RBP, -8), R(RDX));
                load_ext_field(ft, &L->ext[i], RDX, 0, L->off[i]);
                hash_mix_state();
            } else {
                hash_part(ft, L->off[i]);
            }
        }
        break;
    }
    case TYPE_UNION: {
        Layout *L = agg_layout(t);
        movq(M(RBP, -8), R(RAX));
        movl(M(RAX, 0), R(RAX));
        hash_mix_state();
        for (int i = 0; i < L->n; i++) {
            if (!L->ftype[i]) continue;
            int lnext = new_label();
            movq(M(RBP, -8), R(RAX));
            cmpl(IMM(i), M(RAX, 0));
            jcc(CC_NE, lnext);
            hash_part(L->ftype[i], L->payload_off);
            jmp(g_ret_label);
            label(lnext);
        }
        break;
    }
    case TYPE_SLICE: {
        Type *elem = conc(t->slice.elem);
        movq(M(RBP, -8), R(RSI));
        load_len_to(M(RSI, 8), RAX);
        movq(R(RAX), M(RBP, -24));
        movq(M(RSI, 0), R(RSI));
        movq(R(RSI), M(RBP, -8));
        hash_mix_state();
        if (plain_bytes_eq(elem)) {
            movq(M(RBP, -24), R(RDX));
            scale_reg(ty_size(elem), RDX);
            hash_run(0);
        } else {
            hash_elements(elem, 0);
        }
        break;
    }
    case TYPE_OPTION: {
        int64_t is = ty_size(t->option.inner);
        int lnone = new_label();
        movq(M(RBP, -8), R(RAX));
        movzbl(M(RAX, is), R(RAX));
        hash_mix_state();
        movq(M(RBP, -8), R(RAX));
        cmpb(IMM(0), M(RAX, is));
        jcc(CC_E, lnone);
        hash_part(t->option.inner, 0);
        label(lnone);
        break;
    }
    case TYPE_RESULT: {
        int lerr = new_label();
        int32_t code = result_err_off(t);
        movq(M(RBP, -8), R(RAX));
        movslq(M(RAX, code), R(RAX));
        hash_mix_state();
        movq(M(RBP, -8), R(RAX));
        cmpl(IMM(0), M(RAX, code));
        jcc(CC_NE, lerr);
        Type *in = conc(t->result.inner);
        if (in && in->kind != TYPE_VOID) hash_part(in, 0);
        label(lerr);
        break;
    }
    case TYPE_FUNC:
        for (int off = 0; off < 16; off += 8) {
            movq(M(RBP, -8), R(RAX));
            movq(M(RAX, off), R(RAX));
            hash_mix_state();
        }
        break;
    default:
        internal_error((SrcLoc){0}, "no hash for type %s", type_name(t));
        break;
    }
    label(g_ret_label);
    g_ret_label = new_label();
    movq(M(RBP, -16), R(RAX));
    end_function(h->name, false);
}

/* fc_xhash_bytes_(%rdi: state, %rsi: bytes, %rdx: how many): eight at a time,
 * then the rest as one word, from loads that overlap. */
static void emit_hash_bytes_helper(void) {
    begin_function();
    int lwords = new_label(), lrest = new_label(), lfew = new_label(), lmix = new_label();
    movq(R(RDX), R(R8));
    label(lwords);
    cmpq(IMM(8), R(R8));
    jcc(CC_B, lrest);
    movq(M(RSI, 0), R(RAX));
    movq(R(RDI), R(RDX));
    hash_mix();
    movq(R(RAX), R(RDI));
    addq(IMM(8), R(RSI));
    subq(IMM(8), R(R8));
    jmp(lwords);
    label(lrest);
    movq(R(RDI), R(RAX));
    testq(R(R8), R(R8));
    jcc(CC_E, g_ret_label);
    cmpq(IMM(4), R(R8));
    jcc(CC_B, lfew);
    movl(M(RSI, 0), R(RAX));
    movl(MI(RSI, R8, 1, -4), R(RCX));
    shlq(IMM(32), R(RCX));
    orq(R(RCX), R(RAX));
    jmp(lmix);
    label(lfew);                /* the first, middle and last of 1 to 3 */
    movzbl(M(RSI, 0), R(RAX));
    movq(R(R8), R(RCX));
    shrq(IMM(1), R(RCX));
    movzbl(MI(RSI, RCX, 1, 0), R(RCX));
    shlq(IMM(8), R(RCX));
    orq(R(RCX), R(RAX));
    movzbl(MI(RSI, R8, 1, -1), R(RCX));
    shlq(IMM(16), R(RCX));
    orq(R(RCX), R(RAX));
    label(lmix);
    movq(R(RDI), R(RDX));
    hash_mix();
    end_function("fc_xhash_bytes_", false);
}

static void gen_hash(Expr *e) {
    Type *t = conc(e->hash_expr.operand->type);
    gen_expr(e->hash_expr.operand);
    if (needs_eq_func(t)) {
        movq(R(RAX), R(RSI));
        movabsq((int64_t)HASH_SEED, R(RDI));
        call_sym(hash_helper(t));
    } else {
        if (val_kind(t) == VK_FLOAT) {
            (is_f32(t) ? movd(X(0), R(RAX)) : movq(X(0), R(RAX)));
            hash_float_word(t);
        }
        movabsq((int64_t)HASH_SEED, R(RDX));
        hash_mix();
    }
    movq(R(RAX), R(RDX));       /* the last word, 0 */
    xorl(R(RAX), R(RAX));
    hash_mix();
}

/* ================================================================
 * Global data
 * ================================================================ */

typedef struct { int64_t off; int sym; int64_t addend; } Reloc;
typedef struct {
    unsigned char *data;
    int64_t size;
    Reloc *rel;
    int nrel, caprel;
} DataImg;

static void img_put(DataImg *img, int64_t off, uint64_t v, int w) {
    for (int i = 0; i < w && off + i < img->size; i++) img->data[off + i] = (unsigned char)(v >> (8 * i));
}

static void img_reloc(DataImg *img, int64_t off, int sym, int64_t addend) {
    Reloc r = { off, sym, addend };
    DA_APPEND(img->rel, img->nrel, img->caprel, r);
}

/* The data object `img` at label or symbol `sym` in a section. */
static void emit_img(int sec, int sym, DataImg *img, int64_t align) {
    d_align(sec, align >= 16 ? 16 : align >= 8 ? 8 : align >= 4 ? 4 : align >= 2 ? 2 : 1);
    d_def(sec, sym);
    int64_t base = d_size(sec);
    d_bytes(sec, img->data, img->size);
    for (int k = 0; k < img->nrel; k++)
        d_addr_at(sec, base + img->rel[k].off, img->rel[k].sym, img->rel[k].addend);
}

/* Slice literal backings a global's image refers to, emitted ahead of it in
 * its section. */
typedef struct { int label; DataImg img; int64_t align; bool rodata; } Backing;
typedef struct { Backing *items; int count, cap; } Backings;

/* The label of each slice literal backing emitted in this unit, so a module
 * constant's copy of another constant's literal (backing_of) names the same
 * memory: they are one slice. A literal in a function is that function's own,
 * one for each instance of a generic (`fn`, a g_fn_serial; 0 for a global's).
 * `built`: it was laid out empty, to be filled where the literal is reached. */
typedef struct { const Expr *lit; int label; int fn; bool built; } BackingLabel;
static BackingLabel *g_bk_labels;
static int g_bk_n, g_bk_cap;

static int literal_fn(const Expr *lit) {
    return lit->array_lit.in_function ? g_fn_serial : 0;
}

static int backing_label_of(const Expr *lit) {
    for (int i = g_bk_n - 1; i >= 0; i--)
        if (g_bk_labels[i].lit == lit && g_bk_labels[i].fn == literal_fn(lit))
            return g_bk_labels[i].label;
    return -1;
}

static bool g_img_has_reloc;

/* A numeric constant: an integer (in *iv, the canonical pattern of the
 * expression's type) or a float (*fv). */
static bool const_num(Expr *e, bool *isf, int64_t *iv, double *fv) {
    switch (e->kind) {
    case EXPR_INT_LIT:
        *isf = false;
        *iv = canon_const(e->int_lit.value, e->int_lit.lit_type ? e->int_lit.lit_type : e->type);
        return true;
    case EXPR_FLOAT_LIT:
        *isf = true;
        *fv = e->float_lit.lit_type->kind == TYPE_FLOAT32 ? (double)(float)e->float_lit.value
                                                          : e->float_lit.value;
        return true;
    case EXPR_BOOL_LIT: *isf = false; *iv = e->bool_lit.value; return true;
    case EXPR_CHAR_LIT: *isf = false; *iv = e->char_lit.value; return true;
    case EXPR_SIZE_OF: *isf = false; *iv = ty_size(e->size_of_expr.target); return true;
    case EXPR_ALIGN_OF: *isf = false; *iv = ty_align(e->align_of_expr.target); return true;
    case EXPR_GUARD: return const_num(e->guard.body, isf, iv, fv);
    case EXPR_TYPE_VAR_REF: *isf = false; return int_leaf(e, iv);
    case EXPR_FIELD:
        if (e->field.is_type_property) {
            char *endp;
            long long v = strtoll(e->field.codegen_name, &endp, 10);
            if (*e->field.codegen_name && *endp == 0) { *isf = false; *iv = v; return true; }
            Expr *obj = e->field.object;
            Type *pt = obj->kind == EXPR_IDENT ? type_from_name(obj->ident.name, (int)strlen(obj->ident.name)) : NULL;
            if (!pt || !type_prop_value(pt, e->field.name, iv, fv, isf)) return false;
            if (!*isf) *iv = canon_const((uint64_t)*iv, e->type);
            return true;
        }
        if (e->field.is_variant_constructor && conc(e->type)->kind == TYPE_ENUM) {
            *isf = false;
            *iv = enum_variant_value(e->type, e->field.name);
            return true;
        }
        if (e->field.is_extern_const && val_kind(e->type) != VK_AGG && !is_cstr_type(conc(e->type))) {
            if (is_c_fn_const(e->type)) return false;
            if (!extern_const_value(e->field.codegen_name, e->type, iv, fv)) return false;
            *isf = val_kind(e->type) == VK_FLOAT;
            if (!*isf) *iv = canon_const((uint64_t)*iv, e->type);
            return true;
        }
        return false;
    case EXPR_IDENT: {
        Symbol *s = e->ident.resolved_sym;
        if (!e->ident.is_local && s && s->decl && s->decl->kind == DECL_EXTERN &&
            val_kind(e->type) != VK_AGG && !is_cstr_type(conc(e->type)) && s->decl->ext.type &&
            s->decl->ext.type->kind != TYPE_FUNC) {
            if (is_c_fn_const(e->type)) return false;
            if (!extern_const_value(s->decl->ext.name, e->type, iv, fv)) return false;
            *isf = val_kind(e->type) == VK_FLOAT;
            if (!*isf) *iv = canon_const((uint64_t)*iv, e->type);
            return true;
        }
        return false;
    }
    case EXPR_CAST: {
        bool f2; int64_t i2; double d2;
        if (!const_num(e->cast.operand, &f2, &i2, &d2)) return false;
        Type *to = conc(e->cast.target), *from = conc(e->cast.operand->type);
        if (val_kind(to) == VK_FLOAT) {
            *isf = true;
            if (f2) *fv = d2;
            else if (val_kind(from) == VK_INT && !int_signed(from) && int_width(from) == 8) *fv = (double)(uint64_t)i2;
            else *fv = (double)i2;
            if (is_f32(to)) *fv = (double)(float)*fv;
            return true;
        }
        if (val_kind(to) != VK_INT) return false;
        *isf = false;
        if (f2) {
            /* saturating, as the runtime conversion */
            F2i fi = f2i_info(to);
            if (d2 != d2) *iv = 0;
            else if (d2 < fi.lo) *iv = fi.imin;
            else if (d2 >= fi.hi) *iv = fi.imax;
            else if ((conc(to)->kind == TYPE_UINT64 || conc(to)->kind == TYPE_USIZE) && d2 >= 9223372036854775808.0)
                *iv = (int64_t)(uint64_t)d2;
            else *iv = (int64_t)d2;
            *iv = canon_const((uint64_t)*iv, to);
            return true;
        }
        *iv = canon_const((uint64_t)i2, to);
        return true;
    }
    case EXPR_UNARY_PREFIX: {
        bool f2; int64_t i2; double d2;
        if (!const_num(e->unary_prefix.operand, &f2, &i2, &d2)) return false;
        *isf = f2;
        switch (e->unary_prefix.op) {
        case TOK_MINUS:
            if (f2) { *fv = -d2; if (is_f32(e->type)) *fv = (double)(float)*fv; }
            else *iv = canon_const((uint64_t)0 - (uint64_t)i2, e->type);
            return true;
        case TOK_TILDE: *iv = canon_const(~(uint64_t)i2, e->type); return !f2;
        case TOK_BANG: *iv = !i2; return !f2;
        default: return false;
        }
    }
    case EXPR_BINARY: {
        bool fl, fr; int64_t il, ir; double dl, dr;
        if (!const_num(e->binary.left, &fl, &il, &dl) || !const_num(e->binary.right, &fr, &ir, &dr))
            return false;
        Type *lt = conc(e->binary.left->type);
        if (fl || fr) {
            if (!(fl && fr)) return false;
            bool f = is_f32(lt);
            double r;
            switch (e->binary.op) {
            case TOK_PLUS: r = dl + dr; break;
            case TOK_MINUS: r = dl - dr; break;
            case TOK_STAR: r = dl * dr; break;
            case TOK_SLASH: r = dl / dr; break;
            case TOK_EQEQ: *isf = false; *iv = dl == dr; return true;
            case TOK_BANGEQ: *isf = false; *iv = dl != dr; return true;
            case TOK_LT: *isf = false; *iv = dl < dr; return true;
            case TOK_GT: *isf = false; *iv = dl > dr; return true;
            case TOK_LTEQ: *isf = false; *iv = dl <= dr; return true;
            case TOK_GTEQ: *isf = false; *iv = dl >= dr; return true;
            default: return false;
            }
            *isf = true;
            *fv = f ? (double)(float)r : r;
            return true;
        }
        if (val_kind(lt) != VK_INT || !const_binary_op_supported(e->binary.op)) return false;
        uint64_t out;
        if (const_binary_op(e->binary.op, (uint64_t)il, (uint64_t)ir, int_width(lt) * 8,
                            int_signed(lt), &out) != CONST_OP_OK)
            return false;
        *isf = false;
        *iv = const_op_yields_bool(e->binary.op) ? (int64_t)out : canon_const(out, e->type);
        return true;
    }
    default:
        return false;
    }
}

static bool ser(Expr *e, Type *t, DataImg *img, int64_t off, Backings *sec);

/* A slice literal's elements as their own data object; returns its label. */
static int ser_backing(Expr *al, Backings *sec) {
    Type *elem = conc(al->array_lit.elem_type);
    int64_t es = ty_size(elem);
    int64_t N = literal_len(al);
    DataImg img = { 0 };
    img.size = N * es;
    img.data = xcalloc((size_t)(img.size > 0 ? img.size : 1), 1);
    bool ok = true;
    for (int i = 0; i < al->array_lit.elem_count && ok; i++)
        ok = ser(al->array_lit.elems[i], elem, &img, i * es, sec);
    if (!ok) {
        free(img.data);
        free(img.rel);
        return -1;
    }
    Backing b = { new_label(), img, ty_align(elem), al->array_lit.is_const };
    DA_APPEND(sec->items, sec->count, sec->cap, b);
    DA_APPEND(g_bk_labels, g_bk_n, g_bk_cap, ((BackingLabel){ al, b.label, literal_fn(al), false }));
    return b.label;
}

/* Where a place const_address accepts is: a symbol or label, *target, and an
 * offset into it, *off. A backing it names is laid out with `sec` if it has
 * not been yet. */
static bool const_place_addr(const Expr *p, int *target, int64_t *off, Backings *sec) {
    p = skip_guards(p);
    const Symbol *g = const_place_global(p);
    if (g) {
        const Decl *d = g->decl;
        *target = asm_sym(d->let.codegen_name ? d->let.codegen_name : d->let.name);
        *off = 0;
        return true;
    }
    if (p->kind == EXPR_FIELD) {
        if (!const_place_addr(p->field.object, target, off, sec)) return false;
        Layout *L = agg_layout(conc(p->field.object->type));
        for (int i = 0; i < L->n; i++)
            if (strcmp(L->fname[i], p->field.name) == 0) { *off += L->off[i]; return true; }
        return false;
    }
    const Expr *o = skip_guards(p->index.object);
    int64_t i = (int64_t)skip_guards(p->index.index)->int_lit.value;
    if (o->kind == EXPR_ARRAY_LIT) {
        Expr *own = o->array_lit.backing_of ? o->array_lit.backing_of : (Expr *)o;
        int l = backing_label_of(own);
        if (l < 0) l = ser_backing(own, sec);
        if (l < 0) return false;
        *target = l;
        *off = i * ty_size(conc(own->array_lit.elem_type));
        return true;
    }
    if (o->kind == EXPR_FIELD && o->field.fixed_array_type) {
        if (!const_place_addr(o->field.object, target, off, sec)) return false;
        Layout *L = agg_layout(conc(o->field.object->type));
        for (int f = 0; f < L->n; f++)
            if (strcmp(L->fname[f], o->field.name) == 0) {
                *off += L->off[f] + i * ty_size(conc(o->field.fixed_array_type->fixed_array.elem));
                return true;
            }
        return false;
    }
    if (!const_place_addr(o, target, off, sec)) return false;
    *off += agg_layout(conc(o->type))->off[i];
    return true;
}

static bool ser(Expr *e, Type *t, DataImg *img, int64_t off, Backings *sec) {
    t = conc(t);
    ValKind k = val_kind(t);
    if (e->kind == EXPR_GUARD) return ser(e->guard.body, t, img, off, sec);
    if (e->kind == EXPR_DEFAULT) return true;    /* zero */
    if (e->kind == EXPR_CAST && val_kind(conc(e->cast.operand->type)) == VK_AGG &&
        k == VK_AGG)
        return ser(e->cast.operand, t, img, off, sec);
    if (e->kind == EXPR_CAST && t->kind == TYPE_FUNC)   /* adds const, moves no bits */
        return ser(e->cast.operand, t, img, off, sec);
    if (k == VK_INT || k == VK_FLOAT) {
        if (k == VK_INT && fn_static_target(e) == NULL && e->kind == EXPR_CSTRING_LIT) {
            int n;
            unsigned char *b = decode_lit(e->cstring_lit.value, e->cstring_lit.length, &n);
            int l = str_label(b, n);
            free(b);
            img_reloc(img, off, l, 0);
            g_img_has_reloc = true;
            return true;
        }
        if (k == VK_INT && e->kind == EXPR_SOME && is_null_sentinel(t))
            return ser(e->some_expr.value, conc(t->option.inner), img, off, sec);
        if (k == VK_INT && e->kind == EXPR_CAST && t->kind == TYPE_C_FUNC &&
            fn_static_target(e->cast.operand)) {
            bool is_extern;
            const char *sym = static_fn_sym(e->cast.operand, &is_extern);
            if (is_extern) return false;
            img_reloc(img, off, asm_sym(ctramp_sym(sym, conc(e->cast.operand->type))), 0);
            g_img_has_reloc = true;
            return true;
        }
        if (k == VK_INT && e->kind == EXPR_UNARY_PREFIX && e->unary_prefix.op == TOK_AMP &&
            fn_static_target(e->unary_prefix.operand)) {
            img_reloc(img, off, fnval_label(static_fn_value_sym(e->unary_prefix.operand)), 0);
            g_img_has_reloc = true;
            return true;
        }
        if (k == VK_INT && const_address(e, NULL, NULL)) {
            int target;
            int64_t addend;
            if (!const_place_addr(e->unary_prefix.operand, &target, &addend, sec)) return false;
            img_reloc(img, off, target, addend);
            g_img_has_reloc = true;
            return true;
        }
        if (k == VK_INT && e->kind == EXPR_CAST && t->kind == TYPE_POINTER &&
            conc(e->cast.operand->type)->kind == TYPE_POINTER)
            return ser(e->cast.operand, conc(e->cast.operand->type), img, off, sec);
        if (k == VK_INT && e->kind == EXPR_STRUCT_LIT && t->kind == TYPE_STRUCT &&
            t->struc.bits_repr) {       /* a bit-layout literal of constants */
            uint64_t word = 0;
            for (int i = 0; i < e->struct_lit.field_count; i++) {
                const StructField *f = facts_bits_field(t, e->struct_lit.fields[i].name);
                bool fisf; int64_t fiv; double ffv;
                if (!f || !const_num(e->struct_lit.fields[i].value, &fisf, &fiv, &ffv) || fisf)
                    return false;
                int w = f->bit_hi - f->bit_lo;
                uint64_t mask = w >= 64 ? ~0ULL : ((1ULL << w) - 1);
                word |= ((uint64_t)fiv & mask) << f->bit_lo;
            }
            img_put(img, off, word, int_width(t));
            return true;
        }
        bool isf; int64_t iv; double fv;
        if (!const_num(e, &isf, &iv, &fv)) return false;
        if (k == VK_FLOAT) {
            double d = isf ? fv : (double)iv;
            if (is_f32(t)) { float f = (float)d; uint32_t b; memcpy(&b, &f, 4); img_put(img, off, b, 4); }
            else { uint64_t b; memcpy(&b, &d, 8); img_put(img, off, b, 8); }
        } else {
            if (isf) return false;
            img_put(img, off, (uint64_t)iv, int_width(t));
        }
        return true;
    }
    if (k != VK_AGG) return true;
    switch (e->kind) {
    case EXPR_STRING_LIT: {
        int n;
        unsigned char *b = decode_lit(e->string_lit.value, e->string_lit.length, &n);
        int l = str_label(b, n);
        free(b);
        img_reloc(img, off, l, 0);
        img_put(img, off + 8, (uint64_t)n, 8);
        g_img_has_reloc = true;
        return true;
    }
    case EXPR_ARRAY_LIT: {
        int64_t N = literal_len(e);
        if (e->array_lit.elem_count > 0 || N > 0) {
            Expr *own = e->array_lit.backing_of ? e->array_lit.backing_of : e;
            int l = backing_label_of(own);
            if (l < 0) l = ser_backing(own, sec);
            if (l < 0) return false;
            img_reloc(img, off, l, 0);
            g_img_has_reloc = true;
        }
        img_put(img, off + 8, (uint64_t)N, 8);
        return true;
    }
    case EXPR_STRUCT_LIT: {
        for (int i = 0; i < e->struct_lit.field_count; i++) {
            int64_t fo; Type *ft; ExtField *x;
            if (!field_info_x(t, e->struct_lit.fields[i].name, &fo, &ft, &x) || x) return false;
            Type *cft = conc(ft);
            Expr *v = e->struct_lit.fields[i].value;
            if (cft->kind == TYPE_FIXED_ARRAY) {
                Type *elem = conc(cft->fixed_array.elem);
                int64_t es = ty_size(elem);
                if (v->kind == EXPR_DEFAULT) continue;
                if (v->kind == EXPR_STRING_LIT) {
                    int n;
                    unsigned char *b = decode_lit(v->string_lit.value, v->string_lit.length, &n);
                    for (int j = 0; j < n && j < fixarr_size(cft); j++) img_put(img, off + fo + j, b[j], 1);
                    free(b);
                    continue;
                }
                if (v->kind == EXPR_ARRAY_LIT) {
                    for (int j = 0; j < v->array_lit.elem_count; j++)
                        if (!ser(v->array_lit.elems[j], elem, img, off + fo + j * es, sec)) return false;
                    continue;
                }
                return false;
            }
            if (!ser(v, ft, img, off + fo, sec)) return false;
        }
        return true;
    }
    case EXPR_TUPLE_LIT: {
        Layout *L = agg_layout(t);
        for (int i = 0; i < e->tuple_lit.elem_count && i < L->n; i++)
            if (!ser(e->tuple_lit.elems[i], L->ftype[i], img, off + L->off[i], sec)) return false;
        return true;
    }
    case EXPR_SOME: {
        Type *in = conc(t->option.inner);
        if (!ser(e->some_expr.value, in, img, off, sec)) return false;
        img_put(img, off + ty_size(in), 1, 1);
        return true;
    }
    case EXPR_OK:
        return !e->ok_expr.value || ser(e->ok_expr.value, t->result.inner, img, off, sec);
    case EXPR_ERR: {
        bool isf; int64_t iv; double fv;
        if (!const_num(e->err_expr.code, &isf, &iv, &fv) || isf) return false;
        img_put(img, off + result_err_off(t), (uint64_t)iv, 4);
        return true;
    }
    case EXPR_FIELD:
        if (e->field.is_variant_constructor && t->kind == TYPE_UNION) {
            img_put(img, off, (uint64_t)union_variant_index(t, e->field.name), 4);
            return true;
        }
        if (fn_static_target(e)) break;
        return false;
    case EXPR_CALL:
        if (e->call.func->kind == EXPR_FIELD && e->call.func->field.is_variant_constructor &&
            t->kind == TYPE_UNION) {
            const char *vn = e->call.func->field.name;
            img_put(img, off, (uint64_t)union_variant_index(t, vn), 4);
            Type *pt = union_variant_payload(t, vn);
            return ser(e->call.args[0], pt, img, off + agg_layout(t)->payload_off, sec);
        }
        return false;
    default:
        break;
    }
    if (t->kind == TYPE_FUNC && (e->kind == EXPR_FUNC || fn_static_target(e))) {
        if (e->kind == EXPR_FUNC && e->func.capture_count > 0) return false;
        img_reloc(img, off, asm_sym(static_fn_value_sym(e)), 0);
        g_img_has_reloc = true;
        return true;
    }
    return false;
}

static void emit_backings(const Backings *bk) {
    for (int i = 0; i < bk->count; i++) {
        Backing *b = &bk->items[i];
        int sec = !b->rodata ? ASM_DATA : b->img.nrel ? ASM_RELRO : ASM_RODATA;
        emit_img(sec, b->label, &b->img, b->align);
    }
}

static void free_backings(Backings *bk) {
    for (int i = 0; i < bk->count; i++) {
        free(bk->items[i].img.data);
        free(bk->items[i].img.rel);
    }
    free(bk->items);
}

/* The label of a `const` slice literal's elements, laid out the first time it
 * is asked for. *build is set when they are not data this backend can lay out,
 * and the caller stores them. */
static int static_literal_label(Expr *e, bool *build) {
    Expr *own = e->array_lit.backing_of ? e->array_lit.backing_of : e;
    *build = false;
    int l = backing_label_of(own);
    if (l >= 0) {
        for (int i = 0; i < g_bk_n; i++)
            if (g_bk_labels[i].label == l) *build = g_bk_labels[i].built;
        return l;
    }
    Backings bk = { 0 };
    int labels_before = g_bk_n;
    l = ser_backing(own, &bk);
    if (l >= 0) {
        emit_backings(&bk);
    } else {
        g_bk_n = labels_before;   /* none of them was emitted */
        Type *elem = conc(own->array_lit.elem_type);
        int64_t size = literal_len(own) * ty_size(elem), align = ty_align(elem);
        l = new_label();
        d_align(ASM_BSS, align >= 16 ? 16 : align >= 8 ? 8 : align >= 4 ? 4 : align >= 2 ? 2 : 1);
        d_def(ASM_BSS, l);
        d_zero(ASM_BSS, size > 0 ? size : 1);
        BackingLabel bl = { own, l, literal_fn(own), true };
        DA_APPEND(g_bk_labels, g_bk_n, g_bk_cap, bl);
        *build = true;
    }
    free_backings(&bk);
    return l;
}

static Decl **g_runtime_globals;
static int g_rg_n, g_rg_cap;

static void emit_global(Decl *d) {
    const char *name = d->let.codegen_name ? d->let.codegen_name : d->let.name;
    Type *t = conc(d->let.resolved_type);
    int64_t size = ty_size(t), align = ty_align(t);
    if (size == 0) size = 1;
    if (g_debug)
        dbg_global(asm_sym(name), d->let.name, dbg_type_of(t),
                   d->loc.filename ? file_id(d->loc.filename) : 0, d->loc.line);
    if (decl_is_static(d) && d->let.init) {
        DataImg img = { 0 };
        img.size = size;
        img.data = xcalloc((size_t)size, 1);
        g_img_has_reloc = false;
        Backings bk = { 0 };
        int labels_before = g_bk_n;
        bool ok = ser(d->let.init, t, &img, 0, &bk);
        if (ok) {
            /* The constant's own bytes are read-only unless it is a `let mut`;
             * a slice literal's backing only when the literal is `const`. */
            int sec = d->let.is_mut ? ASM_DATA : (g_img_has_reloc ? ASM_RELRO : ASM_RODATA);
            emit_backings(&bk);
            emit_img(sec, asm_sym(name), &img, align);
        } else {
            g_bk_n = labels_before;   /* none of them was emitted */
        }
        free_backings(&bk);
        free(img.data);
        free(img.rel);
        if (ok) return;
    }
    d_align(ASM_BSS, align >= 16 ? 16 : align >= 8 ? 8 : align >= 4 ? 4 : align >= 2 ? 2 : 1);
    d_def(ASM_BSS, asm_sym(name));
    d_zero(ASM_BSS, size);
    DA_APPEND(g_runtime_globals, g_rg_n, g_rg_cap, d);
}

/* The C entry point. It runs the initializers of the constants that could not
 * be laid out as static data first, in its own frame: a slice literal
 * backing there lives for the whole program. Then it builds the str[]
 * arguments and calls fc_main. */
static void emit_c_main(SrcLoc main_def) {
    begin_function();
    g_fn_ret = type_int32();
    g_tco_ok = false;
    int32_t argc = slot_alloc(8, 8), argv = slot_alloc(8, 8);
    movslq(R(RDI), R(RDI));
    movq(R(RDI), fp(argc));
    movq(R(RSI), fp(argv));
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < g_rg_n; i++) {
            Decl *d = g_runtime_globals[i];
            if ((pass == 0) != decl_is_static(d)) continue;
            if (!d->let.init) continue;
            emit_loc(d->loc);
            const char *name = d->let.codegen_name ? d->let.codegen_name : d->let.name;
            defer_push(false);
            gen_expr(d->let.init);
            leaq(RIPREL(asm_sym(name), 0), R(RDX));
            store_val(d->let.resolved_type, RDX, 0);
            defer_pop();
        }
    }
    /* args: a str over each argv string. Under a narrow --len-repr, a string
     * or a count over the stored width fails, reported from "<startup>". */
    SrcLoc startup = { "<startup>", 0, 0 };
    int32_t arr = slot_alloc(8, 8), idx = slot_alloc(8, 8);
    int ltop = new_label(), lgo = new_label();
    movq(fp(argc), R(RAX));
    shlq(IMM(4), R(RAX));
    dyn_alloca_rax();
    movq(R(RAX), fp(arr));
    movq(IMM(0), fp(idx));
    label(ltop);
    movq(fp(idx), R(RAX));
    cmpq(fp(argc), R(RAX));
    jcc(CC_GE, lgo);
    movq(fp(argv), R(RCX));
    movq(MI(RCX, RAX, 8, 0), R(RDI));
    shlq(IMM(4), R(RAX));
    addq(fp(arr), R(RAX));
    movq(R(RDI), M(RAX, 0));
    call_c("strlen");
    len_cap(startup);
    movq(fp(idx), R(RCX));
    shlq(IMM(4), R(RCX));
    addq(fp(arr), R(RCX));
    movq(R(RAX), M(RCX, 8));
    incq(fp(idx));
    jmp(ltop);
    label(lgo);
    if (g_len_repr < 64) {
        movq(fp(argc), R(RAX));
        len_cap(startup);
    }
    movq(fp(arr), R(RDI));
    movq(fp(argc), R(RSI));
if (g_debug && g_file_count > 0) {     /* past the initializers: no FC line */
    x_loc(g_cur, 1, 0);
    g_loc_file = g_loc_line = 0;
}
    call_sym("fc_main");
    int end = end_function("main", true);
    /* A failing initializer runs in it: shown as main. */
    if (g_backtraces) trace_add("main", end, "main", main_def);
}

/* ---- Interactive sessions ----
 * A unit's runner (see x86gen_emit_unit) in place of the C entry point, and
 * the descriptor of the value the unit binds. */

static void emit_unit_runner(const char *sym) {
    begin_function();
    g_fn_ret = type_int32();    /* a `return` at the prompt returns the exit code */
    g_tco_ok = false;
    int32_t next = slot_alloc(8, 8);
    movq(R(RDI), fp(next));
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < g_rg_n; i++) {
            Decl *d = g_runtime_globals[i];
            if ((pass == 0) != decl_is_static(d)) continue;
            if (!d->let.init) continue;
            emit_loc(d->loc);
            defer_push(false);
            gen_expr(d->let.init);
            if (!type_valueless(conc(d->let.resolved_type))) {
                const char *name = d->let.codegen_name ? d->let.codegen_name : d->let.name;
                leaq(RIPREL(asm_sym(name), 0), R(RDX));
                store_val(d->let.resolved_type, RDX, 0);
            }
            defer_pop();
        }
    }
    movq(fp(next), R(RAX));
    call_ind(R(RAX));
    xorl(R(RAX), R(RAX));
    end_function(sym, true);
}

static void desc_byte(Buf *b, unsigned v) {
    char c = (char)v;
    buf_put(b, &c, 1);
}

static void desc_num(Buf *b, uint64_t v, int width) {
    char t[8];
    for (int i = 0; i < width; i++) t[i] = (char)(v >> (8 * i));
    buf_put(b, t, (size_t)width);
}

static void desc_str(Buf *b, const char *s) {
    desc_num(b, strlen(s), 4);
    buf_puts(b, s);
}

/* Beyond this depth a type is shown by name: a type reaching itself through
 * a slice would have no end. */
enum { DESC_DEPTH = 8 };

static void desc_type(Buf *b, Type *t, int depth) {
    t = conc(t);
    if (!t || depth > DESC_DEPTH) {
        desc_byte(b, XD_OPAQUE);
        desc_str(b, t ? type_name(t) : "?");
        return;
    }
    switch (t->kind) {
    case TYPE_INT8: case TYPE_INT16: case TYPE_INT32: case TYPE_INT64: case TYPE_ISIZE:
        desc_byte(b, XD_INT);
        desc_num(b, (uint64_t)int_width(t), 4);
        return;
    case TYPE_UINT8: case TYPE_UINT16: case TYPE_UINT32: case TYPE_UINT64: case TYPE_USIZE:
        desc_byte(b, XD_UINT);
        desc_num(b, (uint64_t)int_width(t), 4);
        return;
    case TYPE_BOOL:
        desc_byte(b, XD_BOOL);
        return;
    case TYPE_FLOAT32: case TYPE_FLOAT64:
        desc_byte(b, XD_FLOAT);
        desc_num(b, (uint64_t)ty_size(t), 4);
        return;
    case TYPE_POINTER:
        desc_byte(b, is_cstr_type(t) ? XD_CSTR : XD_PTR);
        return;
    case TYPE_ANY_PTR:
    case TYPE_C_FUNC:
        desc_byte(b, XD_PTR);
        return;
    case TYPE_FUNC:
        desc_byte(b, XD_FUNC);
        return;
    case TYPE_SLICE:
        if (is_str_type(t)) {
            desc_byte(b, XD_STR);
            desc_num(b, (uint64_t)(g_len_repr / 8), 4);
            return;
        }
        desc_byte(b, XD_SLICE);
        desc_num(b, (uint64_t)(g_len_repr / 8), 4);
        desc_num(b, (uint64_t)ty_size(t->slice.elem), 4);
        desc_type(b, t->slice.elem, depth + 1);
        return;
    case TYPE_FIXED_ARRAY:
        desc_byte(b, XD_ARRAY);
        desc_num(b, (uint64_t)fixarr_size(t), 4);
        desc_num(b, (uint64_t)ty_size(t->fixed_array.elem), 4);
        desc_type(b, t->fixed_array.elem, depth + 1);
        return;
    case TYPE_STRUCT: {
        if (t->struc.bits_repr) {
            desc_byte(b, XD_BITS);
            desc_str(b, type_name(t));
            desc_num(b, (uint64_t)int_width(t), 4);
            desc_num(b, (uint64_t)t->struc.field_count, 4);
            for (int i = 0; i < t->struc.field_count; i++) {
                const StructField *f = &t->struc.fields[i];
                desc_str(b, f->name);
                desc_num(b, (uint64_t)f->bit_lo, 4);
                desc_num(b, (uint64_t)(f->bit_hi - f->bit_lo), 4);
                desc_type(b, f->type, depth + 1);
            }
            return;
        }
        Layout *L = agg_layout(t);
        if (L->ext || t->struc.is_c_union) {
            desc_byte(b, XD_OPAQUE);
            desc_str(b, type_name(t));
            return;
        }
        if (t->struc.is_tuple) {
            desc_byte(b, XD_TUPLE);
            desc_num(b, (uint64_t)L->n, 4);
        } else {
            desc_byte(b, XD_STRUCT);
            desc_str(b, type_name(t));
            desc_num(b, (uint64_t)L->n, 4);
        }
        for (int i = 0; i < L->n; i++) {
            if (!t->struc.is_tuple) desc_str(b, L->fname[i]);
            desc_num(b, (uint64_t)L->off[i], 4);
            desc_type(b, L->ftype[i], depth + 1);
        }
        return;
    }
    case TYPE_UNION: {
        Layout *L = agg_layout(t);
        desc_byte(b, XD_UNION);
        desc_str(b, type_name(t));
        desc_num(b, (uint64_t)L->payload_off, 4);
        desc_num(b, (uint64_t)L->n, 4);
        for (int i = 0; i < L->n; i++) {
            desc_str(b, L->fname[i]);
            desc_byte(b, L->ftype[i] != NULL);
            if (L->ftype[i]) desc_type(b, L->ftype[i], depth + 1);
        }
        return;
    }
    case TYPE_ENUM:
        desc_byte(b, XD_ENUM);
        desc_str(b, type_name(t));
        desc_num(b, (uint64_t)int_width(t), 4);
        desc_byte(b, int_signed(t));
        desc_num(b, (uint64_t)t->enu.variant_count, 4);
        for (int i = 0; i < t->enu.variant_count; i++) {
            desc_num(b, t->enu.variants[i].value_bits, 8);
            desc_str(b, t->enu.variants[i].name);
        }
        return;
    case TYPE_OPTION:
        if (is_null_sentinel(t)) {
            desc_byte(b, XD_OPT_NULL);
        } else {
            desc_byte(b, XD_OPT);
            desc_num(b, (uint64_t)ty_size(t->option.inner), 4);
        }
        desc_type(b, t->option.inner, depth + 1);
        return;
    case TYPE_RESULT: {
        Type *in = conc(t->result.inner);
        bool has = in && in->kind != TYPE_VOID;
        desc_byte(b, XD_RESULT);
        desc_num(b, (uint64_t)result_err_off(t), 4);
        desc_byte(b, has);
        if (has) desc_type(b, in, depth + 1);
        return;
    }
    default:
        desc_byte(b, XD_OPAQUE);
        desc_str(b, type_name(t));
        return;
    }
}

/* ================================================================
 * The C header probe
 *
 * A value only a C header knows (a #define or an enumerator) and the
 * layout of an extern struct are read by compiling and running a small C
 * program that prints them. The answer is cached by the probe's source
 * text, so the C compiler runs only when the declarations change.
 * ================================================================ */

typedef struct { char kind; int64_t iv; double fv; } ProbeVal;
static HMap g_probe;

static bool extern_const_value(const char *cname, Type *t, int64_t *iv, double *fv) {
    HEnt *e = hmap_get(&g_probe, cname, strlen(cname));
    if (!e) return false;
    ProbeVal *pv = e->ptr;
    *iv = pv->iv;
    *fv = pv->fv;
    if (pv->kind == 'F' && val_kind(t) != VK_FLOAT) *iv = (int64_t)pv->fv;
    if (pv->kind != 'F' && val_kind(t) == VK_FLOAT) *fv = (double)pv->iv;
    return true;
}

typedef struct { const char *cname; Type *type; } ConstRef;
typedef struct { ConstRef *items; int count, cap; } ConstRefs;

static void collect_const_refs(Expr *e, void *ctx) {
    if (!e) return;
    ConstRefs *r = ctx;
    const char *cname = NULL;
    Type *t = NULL;
    if (e->kind == EXPR_FIELD && e->field.is_extern_const) {
        cname = e->field.codegen_name;
        t = e->type;
    } else if (e->kind == EXPR_IDENT && !e->ident.is_local && e->ident.resolved_sym &&
               e->ident.resolved_sym->decl && e->ident.resolved_sym->decl->kind == DECL_EXTERN &&
               e->ident.resolved_sym->decl->ext.type &&
               e->ident.resolved_sym->decl->ext.type->kind != TYPE_FUNC) {
        cname = e->ident.resolved_sym->decl->ext.name;
        t = e->type;
    }
    if (cname && !is_c_fn_const(t)) {
        bool seen = false;
        for (int i = 0; i < r->count; i++) if (strcmp(r->items[i].cname, cname) == 0) seen = true;
        if (!seen) { ConstRef c = { cname, t }; DA_APPEND(r->items, r->count, r->cap, c); }
    }
    expr_for_each_child(e, collect_const_refs, ctx);
}

/* ---- The program's C environment: its defines, includes, include path
 * (the sources' directories, then -I), and which headers sit beside its
 * sources (whose functions the C library cannot supply; a header found
 * through -I is a library's, like a system header). ---- */
static Buf g_cdefs, g_cincs, g_ciflags;
static HMap g_cseen;            /* "D:macro" -> value, "I:header" */
static HMap g_local_headers;    /* headers found beside a source file */
static HMap g_extern_lib;       /* extern Decl* (pointer bytes) -> its module's header */
static HMap g_src_dirs;

static void cenv_module(Decl *d, const char *lib) {
    if (d->kind == DECL_EXTERN) {
        if (lib) {
            HEnt *e = hmap_put(&g_extern_lib, arena_dup(g_arena, &d, 1, sizeof d), sizeof d);
            e->ptr = (void *)lib;
        }
        return;
    }
    if (d->kind != DECL_MODULE) return;
    if (d->module.define_macro) {
        char *key = str_sprintf("D:%s", d->module.define_macro);
        HEnt *e = hmap_get(&g_cseen, key, strlen(key));
        if (!e) {
            hmap_put(&g_cseen, key, strlen(key))->ptr = (void *)d->module.define_value;
            buf_printf(&g_cdefs, "#define %s %s\n", d->module.define_macro, d->module.define_value);
        } else {
            if (strcmp((const char *)e->ptr, d->module.define_value) != 0)
                diag_error(d->loc, "conflicting define for '%s': '%s' vs '%s'",
                           d->module.define_macro, (const char *)e->ptr, d->module.define_value);
            free(key);
        }
    }
    if (d->module.from_lib) {
        lib = d->module.from_lib;
        char *key = str_sprintf("I:%s", lib);
        if (!hmap_get(&g_cseen, key, strlen(key))) {
            hmap_put(&g_cseen, key, strlen(key));
            buf_printf(&g_cincs, "#include <%s>\n", lib);
            for (size_t i = 0; i < g_src_dirs.cap; i++) {
                if (!g_src_dirs.e[i].used) continue;
                char *path = str_sprintf("%s/%s", g_src_dirs.e[i].key, lib);
                bool here = access(path, F_OK) == 0;
                free(path);
                if (here) { hmap_put(&g_local_headers, lib, strlen(lib)); break; }
            }
        } else free(key);
    }
    for (int i = 0; i < d->module.decl_count; i++) cenv_module(d->module.decls[i], lib);
}

/* Append " -I<dir>" to the include path, `dir` quoted as one shell word. */
static void add_include_dir(const char *dir) {
    buf_puts(&g_ciflags, " -I'");
    for (const char *p = dir; *p; p++) {
        if (*p == '\'') buf_puts(&g_ciflags, "'\\''");
        else buf_put(&g_ciflags, p, 1);
    }
    buf_puts(&g_ciflags, "'");
}

static void build_cenv(Program *prog, Decl **all, int all_count,
                       const char *const *include_dirs, int ninclude_dirs) {
    for (int i = 0; i < all_count; i++) {
        const char *fn = all[i]->loc.filename;
        if (!fn) continue;
        const char *slash = strrchr(fn, '/');
        char *dir = slash ? str_ndup(fn, (size_t)(slash - fn)) : str_dup(".");
        if (!hmap_get(&g_src_dirs, dir, strlen(dir))) {
            hmap_put(&g_src_dirs, dir, strlen(dir));
            add_include_dir(dir);
        } else free(dir);
    }
    for (int i = 0; i < ninclude_dirs; i++) add_include_dir(include_dirs[i]);
    for (int i = 0; i < prog->decl_count; i++) cenv_module(prog->decls[i], NULL);
}

static void free_cenv(void) {
    buf_free(&g_cdefs); buf_free(&g_cincs); buf_free(&g_ciflags);
    for (size_t i = 0; i < g_cseen.cap; i++) if (g_cseen.e[i].used) free((char *)g_cseen.e[i].key);
    for (size_t i = 0; i < g_src_dirs.cap; i++) if (g_src_dirs.e[i].used) free((char *)g_src_dirs.e[i].key);
    hmap_free(&g_cseen); hmap_free(&g_src_dirs); hmap_free(&g_local_headers); hmap_free(&g_extern_lib);
}

/* Whether an extern comes from a header beside the sources, so its code is
 * compiled into the shim rather than taken from a library. */
static bool extern_via_shim(const Decl *d) {
    if (!d) return false;
    HEnt *e = hmap_get(&g_extern_lib, (const char *)&d, sizeof d);
    if (!e) return false;
    const char *lib = e->ptr;
    return hmap_get(&g_local_headers, lib, strlen(lib)) != NULL;
}

static HMap g_shim_used;    /* C names the shim holds a pointer for */

static const char *shim_ref(const char *cname) {
    if (!hmap_get(&g_shim_used, cname, strlen(cname))) hmap_put(&g_shim_used, cname, strlen(cname));
    return cname;
}

/* The shim's pointer to a C function from a local header. */
static int xp_sym(const char *cname) {
    char *name = str_sprintf("fc_xp_%s", cname);
    int s = asm_sym(name);
    free(name);
    return s;
}

/* ---- The C compiler's cache ----
 * The probe's output and the shim's object are kept in $XDG_CACHE_HOME/fcc
 * (else ~/.cache/fcc), keyed by the C compiler, the include path (the -I
 * options, and CPATH and C_INCLUDE_PATH, which the compiler reads too) and
 * the C source. An entry also lists every file the compiler read, system
 * headers included, with its size and times, and every place in the header
 * search where a new file would have been read instead of one of them. It is
 * used only while each file is unchanged and each place still empty: editing
 * a header, or adding one that shadows it, compiles again. An entry is
 *     fcc-cache 2
 *     <size> <mtime s> <mtime ns> <ctime s> <ctime ns> <path>     (per file)
 *     ! <path>                                    (per place that must not exist)
 *     -
 *     <the output> */

#define CACHE_MAGIC "fcc-cache 2\n"

static void put_dep(Buf *b, const char *path, const struct stat *st) {
    buf_printf(b, "%lld %lld %ld %lld %ld %s\n", (long long)st->st_size,
               (long long)st->st_mtim.tv_sec, (long)st->st_mtim.tv_nsec,
               (long long)st->st_ctim.tv_sec, (long)st->st_ctim.tv_nsec, path);
}

/* The output in the cache entry at `path`, with its length in *len; NULL if
 * there is no entry or a file it lists has changed since. */
static char *cache_read(const char *path, int *len) {
    int n = 0;
    char *e = read_file(path, &n);
    if (!e) return NULL;
    size_t ml = strlen(CACHE_MAGIC);
    bool ok = (size_t)n >= ml && memcmp(e, CACHE_MAGIC, ml) == 0;
    char *p = e + ml, *end = e + n;
    Buf now = { 0 };
    while (ok) {
        char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) { ok = false; break; }
        if (eol - p == 1 && *p == '-') { p = eol + 1; break; }
        if (eol - p > 2 && p[0] == '!' && p[1] == ' ') {
            char *place = str_ndup(p + 2, (size_t)(eol - p - 2));
            struct stat st;
            ok = stat(place, &st) != 0;
            free(place);
            p = eol + 1;
            continue;
        }
        /* the path follows five numbers; the line must read the same now */
        char *q = p;
        for (int i = 0; i < 5 && q; i++) {
            q = memchr(q, ' ', (size_t)(eol - q));
            if (q) q++;
        }
        char *dep = q ? str_ndup(q, (size_t)(eol - q)) : NULL;
        struct stat st;
        now.len = 0;
        ok = dep && stat(dep, &st) == 0;
        if (ok) {
            put_dep(&now, dep, &st);
            ok = now.len == (size_t)(eol + 1 - p) && memcmp(now.p, p, now.len) == 0;
        }
        free(dep);
        p = eol + 1;
    }
    buf_free(&now);
    if (!ok) { free(e); return NULL; }
    *len = (int)(end - p);
    memmove(e, p, (size_t)*len);
    e[*len] = '\0';
    return e;
}

/* Whether a file was last changed before `start`, when the compiler began,
 * by a margin: one changed later may have changed while the compiler read it. */
static bool settled(const struct stat *st, time_t start) {
    return st->st_mtim.tv_sec < start - 1 && st->st_ctim.tv_sec < start - 1;
}

/* The compiler's header search, in its order, from the list that -Wp,-v
 * has gcc and clang print to stderr (`err`): the directories it searched,
 * without trailing slashes, and those it skipped for not existing. False
 * when `err` holds no list. */
typedef struct { char **dirs; int n, cap; char **missing; int nmissing, capmissing; } Search;

static bool search_read(const char *err, Search *s) {
    static const char skipped[] = "ignoring nonexistent directory \"";
    bool in_list = false;
    for (const char *p = err; *p; ) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len >= sizeof skipped && memcmp(p, skipped, sizeof skipped - 1) == 0 &&
            p[len - 1] == '"') {
            char *dir = str_ndup(p + sizeof skipped - 1, len - sizeof skipped);
            DA_APPEND(s->missing, s->nmissing, s->capmissing, dir);
        } else if (strncmp(p, "#include ", 9) == 0 && len > 29 &&
                   memcmp(p + len - 20, " search starts here:", 20) == 0) {
            in_list = true;
        } else if (len == 19 && memcmp(p, "End of search list.", 19) == 0) {
            return in_list;
        } else if (in_list && len > 1 && p[0] == ' ') {
            while (len > 2 && p[len - 1] == '/') len--;
            DA_APPEND(s->dirs, s->n, s->cap, str_ndup(p + 1, len - 1));
        }
        p += len + (eol != NULL);
    }
    return false;
}

static void search_free(Search *s) {
    for (int i = 0; i < s->n; i++) free(s->dirs[i]);
    for (int i = 0; i < s->nmissing; i++) free(s->missing[i]);
    free(s->dirs);
    free(s->missing);
}

/* The name `path` has relative to directory `dir` (as the compiler spells a
 * header it found there: "inc/x.h" in "inc", "x.h" in "."), or NULL when the
 * path is not inside it. */
static const char *name_in(const char *dir, const char *path) {
    if (strcmp(dir, ".") == 0) {
        if (path[0] == '/') return NULL;
        while (path[0] == '.' && path[1] == '/') path += 2;
        return path;
    }
    size_t n = strlen(dir);
    if (strncmp(path, dir, n) != 0 || (path[n] != '/' && dir[n - 1] != '/')) return NULL;
    path += n;
    while (*path == '/') path++;
    return *path ? path : NULL;
}

/* Append to *b the places where a file would shadow the header the compiler
 * read at `path`: its name in each directory searched before the one it was
 * found in. A place that is empty must stay so ("! <place>"), and a missing
 * directory on its way stands for every place inside it ("! /usr/local/
 * include/SDL2" for all of SDL's headers); one that holds a file (which
 * #include_next reads past) must stay as it is. A path inside
 * two directories of the search (/usr/include/x86_64-linux-gnu/bits/types.h)
 * is covered under each name it may have been included by. `seen` keeps the
 * places recorded, with keys the caller frees. False when a file in one of
 * them changed too close to `start`. */
static bool cache_shadows(const char *path, const Search *s, time_t start, HMap *seen, Buf *b) {
    for (int k = 0; k < s->n; k++) {
        const char *name = name_in(s->dirs[k], path);
        if (!name) continue;
        for (int j = 0; j < k; j++) {
            char *place = NULL;
            struct stat st;
            bool exists = true;
            for (const char *c = name; exists; c++) {
                if (*c && *c != '/') continue;
                free(place);
                place = str_sprintf("%s/%.*s", s->dirs[j], (int)(c - name), name);
                exists = stat(place, &st) == 0;
                if (!*c) break;
            }
            if (hmap_get(seen, place, strlen(place))) { free(place); continue; }
            hmap_put(seen, place, strlen(place));
            if (!exists) buf_printf(b, "! %s\n", place);
            else if (settled(&st, start)) put_dep(b, place, &st);
            else return false;
        }
    }
    return true;
}

/* Append an entry line to *b for each file the dependency file `depfile`
 * (written by -MD -MT x) lists, except those under `skip`, the work
 * directory, and for each place that would shadow one in the header search
 * `s`. A directory the compiler skipped for not existing must still not
 * exist: created, it may shadow anything. False if a file cannot be read, or
 * was changed too close to `start`, when the compiler began: it may have
 * changed while the compiler read it. */
static bool cache_deps(const char *depfile, const char *skip, time_t start,
                       const Search *s, Buf *b) {
    char *d = read_file(depfile, NULL);
    bool ok = d && strncmp(d, "x:", 2) == 0;
    Buf name = { 0 };
    HMap seen = { 0 };
    for (const char *p = ok ? d + 2 : ""; ok; ) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || (*p == '\\' && p[1] == '\n'))
            p += *p == '\\' ? 2 : 1;
        if (!*p) break;
        /* a name, in make's quoting: "\ " and "\#" for the character, "$$" for '$' */
        name.len = 0;
        for (; *p && *p != ' ' && *p != '\t' && *p != '\n' && !(*p == '\\' && p[1] == '\n'); p++) {
            if ((*p == '\\' && (p[1] == ' ' || p[1] == '#')) || (*p == '$' && p[1] == '$')) p++;
            buf_put(&name, p, 1);
        }
        if (strncmp(name.p, skip, strlen(skip)) == 0) continue;
        struct stat st;
        ok = stat(name.p, &st) == 0 && settled(&st, start);
        if (ok) put_dep(b, name.p, &st);
        if (ok) ok = cache_shadows(name.p, s, start, &seen, b);
    }
    for (int i = 0; ok && i < s->nmissing; i++) {
        struct stat st;
        ok = stat(s->missing[i], &st) != 0;
        buf_printf(b, "! %s\n", s->missing[i]);
    }
    for (size_t i = 0; i < seen.cap; i++) if (seen.e[i].used) free((char *)seen.e[i].key);
    hmap_free(&seen);
    buf_free(&name);
    free(d);
    return ok;
}

/* Write a cache entry whole: into a new file beside it, renamed over it, so
 * an fcc running alongside never reads part of one. */
static void cache_write(const char *dir, const char *path, const Buf *entry) {
    char *mk = str_sprintf("mkdir -p '%s'", dir);
    bool have_dir = system(mk) == 0;
    free(mk);
    if (!have_dir) return;
    char *tmp = str_sprintf("%s.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd >= 0) {
        FILE *f = fdopen(fd, "wb");
        bool ok = f && fwrite(entry->p, 1, entry->len, f) == entry->len;
        if (f) ok = fclose(f) == 0 && ok;
        else close(fd);
        if (!ok || rename(tmp, path) != 0) remove(tmp);
    }
    free(tmp);
}

/* Compile C source `src` with the program's include path and return the
 * output: the program's stdout ("probe") or the relocatable object ("shim"),
 * with its length in *len. Cached, so the C compiler runs only when the
 * source or a header it includes changes. NULL on failure (reported). */
static char *cc_cached(const char *kind, Buf *src, int *len) {
    const char *cc = getenv("CC");
    if (!cc || !*cc) cc = "cc";
    const char *ifl = g_ciflags.p ? g_ciflags.p : "";
    const char *env_paths[] = { "CPATH", "C_INCLUDE_PATH" };
    Buf key = { 0 };
    buf_puts(&key, kind); buf_put(&key, "", 1);
    buf_puts(&key, cc); buf_put(&key, "", 1);
    buf_puts(&key, ifl); buf_put(&key, "", 1);
    for (int i = 0; i < 2; i++) {
        const char *v = getenv(env_paths[i]);
        buf_puts(&key, v ? v : ""); buf_put(&key, "", 1);
    }
    buf_put(&key, src->p, src->len);
    uint64_t h = hash_bytes(key.p, key.len);
    buf_free(&key);
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char *cache_dir = xdg && *xdg ? str_sprintf("%s/fcc", xdg)
                    : str_sprintf("%s/.cache/fcc", home ? home : "/tmp");
    char *cache = str_sprintf("%s/%s-%016llx", cache_dir, kind, (unsigned long long)h);
    char *text = cache_read(cache, len);
    if (text) { free(cache); free(cache_dir); return text; }
    const char *tmp = getenv("TMPDIR");
    char *work = str_sprintf("%s/fcc-%s-XXXXXX", tmp && *tmp ? tmp : "/tmp", kind);
    if (!mkdtemp(work)) {
        diag_error_simple("native backend: cannot create a work directory for the C %s", kind);
        free(work); free(cache); free(cache_dir);
        return NULL;
    }
    char *cpath = str_sprintf("%s/x.c", work);
    FILE *f = fopen(cpath, "w");
    if (f) { fwrite(src->p, 1, src->len, f); fclose(f); }
    /* -Wp,-v: the header search, for the cache entry, printed before
     * anything else the compiler says */
    char *cmd = strcmp(kind, "probe") == 0
        ? str_sprintf("%s -w -Wp,-v -MD -MF '%s/deps' -MT x -o '%s/x' '%s'%s 2>'%s/err' && "
                      "'%s/x' >'%s/out'",
                      cc, work, work, cpath, ifl, work, work, work)
        : str_sprintf("%s -w -Wp,-v -c -O1 -fPIC -fno-asynchronous-unwind-tables -MD -MF '%s/deps' "
                      "-MT x -o '%s/out' '%s'%s 2>'%s/err'",
                      cc, work, work, cpath, ifl, work);
    time_t start = time(NULL);
    int rc = system(cmd);
    char *errp = str_sprintf("%s/err", work);
    char *err = read_file(errp, NULL);
    free(errp);
    if (rc != 0) {
        const char *msg = err ? err : "";
        const char *list_end = strstr(msg, "End of search list.\n");
        if (list_end) msg = list_end + 20;
        diag_error_simple("native backend: the C %s failed:\n%s", kind, msg);
    } else {
        char *outp = str_sprintf("%s/out", work);
        text = read_file(outp, len);
        free(outp);
        if (text) {
            Buf entry = { 0 };
            buf_puts(&entry, CACHE_MAGIC);
            char *depf = str_sprintf("%s/deps", work);
            char *skip = str_sprintf("%s/", work);
            Search search = { 0 };
            if (err && search_read(err, &search) && cache_deps(depf, skip, start, &search, &entry)) {
                buf_puts(&entry, "-\n");
                buf_put(&entry, text, (size_t)*len);
                cache_write(cache_dir, cache, &entry);
            }
            search_free(&search);
            free(skip); free(depf);
            buf_free(&entry);
        }
    }
    free(err);
    char *rm = str_sprintf("rm -f '%s/x' '%s/x.c' '%s/err' '%s/out' '%s/deps'; rmdir '%s'",
                           work, work, work, work, work, work);
    if (system(rm) != 0) { /* leftovers in TMPDIR are harmless */ }
    free(rm); free(cmd); free(cpath); free(work); free(cache); free(cache_dir);
    return text;
}

/* The shim: a pointer to each extern from a local header, and the value of
 * each C function pointer constant, compiled to an object and merged into the
 * output (header functions are often static or inline, so taking their address
 * makes the C compiler emit them). */
static char *build_shim(int *len) {
    if (g_shim_used.n == 0) return NULL;
    Buf src = { 0 };
    buf_puts(&src, "/* fcc native-backend shim */\n");
    if (g_cdefs.len) buf_put(&src, g_cdefs.p, g_cdefs.len);
    if (g_cincs.len) buf_put(&src, g_cincs.p, g_cincs.len);
    if (g_inline_asm.len) {
        buf_puts(&src, "#include <stdint.h>\n");
        buf_put(&src, g_inline_asm.p, g_inline_asm.len);
    }
    /* in a stable order, so the cache hits */
    const char **names = xcalloc(g_shim_used.n, sizeof(char*));
    size_t k = 0;
    for (size_t i = 0; i < g_shim_used.cap; i++) if (g_shim_used.e[i].used) names[k++] = g_shim_used.e[i].key;
    for (size_t i = 1; i < k; i++)
        for (size_t j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
            const char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t;
        }
    for (size_t i = 0; i < k; i++) buf_printf(&src, "void *fc_xp_%s = (void *)(%s);\n", names[i], names[i]);
    free(names);
    char *obj = cc_cached("shim", &src, len);
    buf_free(&src);
    return obj;
}

static void probe_parse(const char *text) {
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char *line = str_ndup(p, len);
        char kind = line[0];
        char *rest = line + 2;
        char *sp = strchr(rest, ' ');
        if (len > 2 && sp) {
            *sp = 0;
            const char *name = rest;
            const char *val = sp + 1;
            if (kind == 'C' || kind == 'U' || kind == 'F' || kind == 'S') {
                ProbeVal *pv = arena_alloc(g_arena, sizeof(ProbeVal));
                pv->kind = kind;
                pv->iv = 0;
                pv->fv = 0;
                if (kind == 'C') pv->iv = strtoll(val, NULL, 10);
                else if (kind == 'U') pv->iv = (int64_t)strtoull(val, NULL, 10);
                else if (kind == 'F') pv->fv = strtod(val, NULL);
                else {
                    size_t hl = strlen(val);
                    unsigned char *bytes = xmalloc(hl / 2 + 1);
                    int n = 0;
                    for (size_t i = 0; i + 1 < hl; i += 2) {
                        unsigned v;
                        sscanf(val + i, "%2x", &v);
                        bytes[n++] = (unsigned char)v;
                    }
                    pv->iv = str_label(bytes, n);
                    free(bytes);
                }
                char *k = arena_strdup(g_arena, name, (int)strlen(name));
                hmap_put(&g_probe, k, strlen(k))->ptr = pv;
            } else if (kind == 'L') {
                /* L <key> <size> <align>, then its O and B lines */
                long long sz = 0, al = 0;
                sscanf(val, "%lld %lld", &sz, &al);
                ProbedLayout *pl = arena_alloc(g_arena, sizeof(ProbedLayout));
                memset(pl, 0, sizeof *pl);
                pl->size = sz;
                pl->align = al;
                char *k = arena_strdup(g_arena, name, (int)strlen(name));
                hmap_put(&g_probed_layouts, k, strlen(k))->ptr = pl;
            } else if (kind == 'O' || kind == 'B') {
                /* O <key> <field> <offset> <size>  |  B <key> <field> <bit> <width> <signed> */
                char *fname = xmalloc(strlen(val) + 1);
                long long a = 0, b = 0, c = 0;
                int got = sscanf(val, "%s %lld %lld %lld", fname, &a, &b, &c);
                if (got >= 3) {
                    HEnt *le = hmap_get(&g_probed_layouts, name, strlen(name));
                    if (le) {
                        ProbedLayout *pl = le->ptr;
                        if (pl->n == pl->cap) {
                            int nc = pl->cap ? pl->cap * 2 : 8;
                            ProbedField *nf = arena_alloc(g_arena, sizeof(ProbedField) * (size_t)nc);
                            if (pl->n) memcpy(nf, pl->f, sizeof(ProbedField) * (size_t)pl->n);
                            pl->f = nf;
                            pl->cap = nc;
                        }
                        ProbedField *pf = &pl->f[pl->n++];
                        memset(pf, 0, sizeof *pf);
                        pf->name = arena_strdup(g_arena, fname, (int)strlen(fname));
                        if (kind == 'O') { pf->off = a; pf->csize = b; }
                        else { pf->scanned = true; pf->bit_off = a; pf->bit_width = b; pf->csigned = c != 0; }
                    }
                }
                free(fname);
            }
        }
        free(line);
        if (!eol) break;
        p = eol + 1;
    }
}

/* The extern struct fields the program reads or writes, "S:tag|field": the
 * probe asks only about these, as the C compiler checks only these. */
static HMap g_field_refs;

static void note_field(Type *st, const char *fname) {
    st = conc(st);
    if (!st || st->kind != TYPE_STRUCT || !st->struc.c_name || st->struc.is_tuple) return;
    char *k = str_sprintf("%c:%s|%s", st->struc.is_c_union ? 'C' : 'S', st->struc.c_name, fname);
    if (!hmap_get(&g_field_refs, k, strlen(k))) hmap_put(&g_field_refs, k, strlen(k));
    else free(k);
}

static void note_eq_type(Type *t, int depth) {
    t = conc(t);
    if (!t || depth > 16) return;
    switch (t->kind) {
    case TYPE_STRUCT:
        for (int i = 0; i < t->struc.field_count; i++) {
            note_field(t, t->struc.fields[i].name);
            note_eq_type(t->struc.fields[i].type, depth + 1);
        }
        break;
    case TYPE_UNION:
        for (int i = 0; i < t->unio.variant_count; i++)
            if (t->unio.variants[i].payload) note_eq_type(t->unio.variants[i].payload, depth + 1);
        break;
    case TYPE_OPTION: note_eq_type(t->option.inner, depth + 1); break;
    case TYPE_RESULT: note_eq_type(t->result.inner, depth + 1); break;
    case TYPE_SLICE: note_eq_type(t->slice.elem, depth + 1); break;
    case TYPE_FIXED_ARRAY: note_eq_type(t->fixed_array.elem, depth + 1); break;
    default: break;
    }
}

static void note_pat(Pattern *p, Type *t) {
    t = conc(t);
    if (!p || !t || type_contains_type_var(t)) return;   /* extern structs are never generic */
    switch (p->kind) {
    case PAT_STRUCT:
        for (int i = 0; i < p->struc.field_count; i++) {
            note_field(t, p->struc.fields[i].name);
            int64_t off; Type *ft;
            if (t->kind == TYPE_STRUCT && field_info(t, p->struc.fields[i].name, &off, &ft))
                note_pat(p->struc.fields[i].pattern, ft);
        }
        break;
    case PAT_SOME: if (t->kind == TYPE_OPTION) note_pat(p->some_pat.inner, t->option.inner); break;
    case PAT_OK: if (t->kind == TYPE_RESULT) note_pat(p->some_pat.inner, t->result.inner); break;
    case PAT_VARIANT: if (p->variant.payload) note_pat(p->variant.payload, union_variant_payload(t, p->variant.variant)); break;
    case PAT_TUPLE:
        for (int i = 0; i < p->tuple_pat.pattern_count; i++)
            note_pat(p->tuple_pat.patterns[i], p->tuple_pat.resolved_types ? p->tuple_pat.resolved_types[i] : NULL);
        break;
    case PAT_OR:
        for (int i = 0; i < p->or_pat.alt_count; i++) note_pat(p->or_pat.alts[i], t);
        break;
    default: break;
    }
}

static void collect_field_refs(Expr *e, void *ctx) {
    if (!e) return;
    switch (e->kind) {
    case EXPR_FIELD:
        if (!e->field.codegen_name && !e->field.is_variant_constructor && !e->field.is_type_property)
            note_field(e->field.object->type, e->field.name);
        break;
    case EXPR_DEREF_FIELD: {
        Type *pt = conc(e->field.object->type);
        if (pt && pt->kind == TYPE_POINTER) note_field(pt->pointer.pointee, e->field.name);
        break;
    }
    case EXPR_STRUCT_LIT:
        for (int i = 0; i < e->struct_lit.field_count; i++) note_field(e->type, e->struct_lit.fields[i].name);
        break;
    case EXPR_BINARY:
        if (op_calls_eq(e->binary.op, e->binary.left->type) ||
            op_calls_cmp(e->binary.op, e->binary.left->type))
            note_eq_type(e->binary.left->type, 0);
        break;
    case EXPR_MATCH:
        for (int i = 0; i < e->match_expr.arm_count; i++)
            note_pat(e->match_expr.arms[i].pattern, e->match_expr.subject->type);
        break;
    case EXPR_LET_DESTRUCT:
        note_pat(e->let_destruct.pattern, e->let_destruct.init_type);
        break;
    case EXPR_FOR:
        if (e->for_expr.var_pattern) {
            Type *it = conc(e->for_expr.iter->type);
            if (it && it->kind == TYPE_SLICE) note_pat(e->for_expr.var_pattern, it->slice.elem);
        }
        break;
    default:
        break;
    }
    expr_for_each_child(e, collect_field_refs, ctx);
}

static void collect_extern_structs(Decl *d, Decl ***out, int *n, int *cap) {
    if (d->kind == DECL_MODULE) {
        for (int i = 0; i < d->module.decl_count; i++)
            collect_extern_structs(d->module.decls[i], out, n, cap);
    } else if (d->kind == DECL_STRUCT && d->struc.is_extern) {
        DA_APPEND(*out, *n, *cap, d);
    }
}

static void run_probe(Program *prog, Decl **all, int all_count, MonoTable *mono) {
    ConstRefs refs = { 0 };
    for (int i = 0; i < all_count; i++)
        if (all[i]->kind == DECL_LET && all[i]->let.init) {
            collect_const_refs(all[i]->let.init, &refs);
            collect_field_refs(all[i]->let.init, NULL);
        }
    (void)mono;
    Decl **structs = NULL;
    int ns = 0, ncap = 0;
    for (int i = 0; i < prog->decl_count; i++)
        collect_extern_structs(prog->decls[i], &structs, &ns, &ncap);
    if (refs.count == 0 && ns == 0) {
        for (size_t i = 0; i < g_field_refs.cap; i++) if (g_field_refs.e[i].used) free((char *)g_field_refs.e[i].key);
        hmap_free(&g_field_refs);
        free(refs.items);
        return;
    }

    Buf src = { 0 };
    buf_puts(&src, "/* fcc native-backend header probe */\n");
    if (g_cdefs.len) buf_put(&src, g_cdefs.p, g_cdefs.len);
    if (g_cincs.len) buf_put(&src, g_cincs.p, g_cincs.len);
    buf_puts(&src, "#include <stdio.h>\n#include <stdint.h>\n#include <stddef.h>\n#include <string.h>\n"
                   "static void hx(const char *s) { while (*s) printf(\"%02x\", (unsigned char)*s++); }\n"
                   "static void bits(const char *k, const char *f, const unsigned char *b, size_t n, int neg) {\n"
                   "    int lo = -1, cnt = 0;\n"
                   "    for (size_t i = 0; i < n * 8; i++) if ((b[i / 8] >> (i % 8)) & 1) { if (lo < 0) lo = (int)i; cnt++; }\n"
                   "    printf(\"B %s %s %d %d %d\\n\", k, f, lo, cnt, neg);\n"
                   "}\n"
                   "int main(void) {\n");
    for (int i = 0; i < refs.count; i++) {
        Type *t = conc(refs.items[i].type);
        const char *c = refs.items[i].cname;
        if (is_cstr_type(t))
            buf_printf(&src, "    printf(\"S %s \"); hx((const char *)(%s)); printf(\"\\n\");\n", c, c);
        else if (type_is_float(t))
            buf_printf(&src, "    printf(\"F %s %%a\\n\", (double)(%s));\n", c, c);
        else if (t->kind == TYPE_POINTER || t->kind == TYPE_ANY_PTR)
            buf_printf(&src, "    printf(\"U %s %%llu\\n\", (unsigned long long)(uintptr_t)(%s));\n", c, c);
        else if (val_kind(t) == VK_INT && !int_signed(t) && int_width(t) == 8)
            buf_printf(&src, "    printf(\"U %s %%llu\\n\", (unsigned long long)(%s));\n", c, c);
        else
            buf_printf(&src, "    printf(\"C %s %%lld\\n\", (long long)(%s));\n", c, c);
    }
    for (int i = 0; i < ns; i++) {
        Decl *d = structs[i];
        const char *kw = d->struc.is_c_union ? "union" : "struct";
        const char *tag = d->struc.c_name ? d->struc.c_name : d->struc.name;
        char *key = arena_sprintf(g_arena, "%c:%s", d->struc.is_c_union ? 'C' : 'S', tag);
        buf_printf(&src, "    printf(\"L %s %%zu %%zu\\n\", sizeof(%s %s), _Alignof(%s %s));\n",
                   key, kw, tag, kw, tag);
        for (int f = 0; f < d->struc.field_count; f++) {
            const char *fn = d->struc.fields[f].name;
            char *rk = str_sprintf("%s|%s", key, fn);
            bool used = hmap_get(&g_field_refs, rk, strlen(rk)) != NULL;
            free(rk);
            if (!used) continue;
            Type *ft = conc(d->struc.fields[f].type);
            bool scan = ft && (type_is_integer(ft) || ft->kind == TYPE_BOOL || ft->kind == TYPE_ENUM);
            if (scan)
                buf_printf(&src, "    { %s %s s; memset(&s, 0, sizeof s); s.%s = -1; "
                                 "bits(\"%s\", \"%s\", (const unsigned char *)&s, sizeof s, s.%s < 0); }\n",
                           kw, tag, fn, key, fn, fn);
            else
                buf_printf(&src, "    printf(\"O %s %s %%zu %%zu\\n\", offsetof(%s %s, %s), "
                                 "sizeof(((%s %s *)0)->%s));\n",
                           key, fn, kw, tag, fn, kw, tag, fn);
        }
    }
    buf_puts(&src, "    return 0;\n}\n");
    int tlen = 0;
    char *text = cc_cached("probe", &src, &tlen);
    if (text) probe_parse(text);
    free(text);
    buf_free(&src);
    for (size_t i = 0; i < g_field_refs.cap; i++) if (g_field_refs.e[i].used) free((char *)g_field_refs.e[i].key);
    hmap_free(&g_field_refs);
    free(refs.items);
    free(structs);
}

/* ================================================================
 * Driver
 * ================================================================ */

static void flatten(Decl **decls, int n, Decl ***out, int *count, int *cap) {
    for (int i = 0; i < n; i++) {
        if (decls[i]->kind == DECL_MODULE) flatten(decls[i]->module.decls, decls[i]->module.decl_count, out, count, cap);
        else DA_APPEND(*out, *count, *cap, decls[i]);
    }
}

static bool is_generic(Decl *d) {
    switch (d->kind) {
    case DECL_STRUCT: return d->struc.is_generic;
    case DECL_UNION: return d->unio.is_generic;
    case DECL_LET: return d->let.is_generic;
    default: return false;
    }
}

/* The program, or with `unit` one unit of an interactive session (see
 * x86gen_emit_unit). */
static void emit_program(Program *prog, Obj *obj, MonoTable *mono,
                         Arena *arena, InternTable *intern, SymbolTable *symtab,
                         const char *const *include_dirs, int ninclude_dirs, bool backtraces,
                         X86Unit *unit) {
    g_too_deep = false;
    g_backtraces = backtraces;
    g_mono = mono;
    g_arena = arena;
    g_intern = intern;
    g_symtab = symtab;

    Decl **all = NULL;
    int n = 0, cap = 0;
    flatten(prog->decls, prog->decl_count, &all, &n, &cap);

    /* A unit's C environment is the whole session's. */
    Program env_prog = { 0 };
    Program *env = prog;
    Decl **env_all = all;
    int env_n = n, env_cap = 0;
    if (unit) {
        env_prog.decls = unit->env;
        env_prog.decl_count = unit->env_count;
        env = &env_prog;
        env_all = NULL;
        env_n = 0;
        flatten(unit->env, unit->env_count, &env_all, &env_n, &env_cap);
    }

    asm_init(obj);
    build_cenv(env, env_all, env_n, include_dirs, ninclude_dirs);
    run_probe(env, env_all, env_n, mono);
    if (diag_error_count() > 0) goto done;

    /* Globals. A unit's statement that yields nothing has no storage, but
     * its initializer runs. */
    for (int i = 0; i < n; i++) {
        Decl *d = all[i];
        if (d->kind != DECL_LET || decl_is_function(d) || is_generic(d)) continue;
        if (unit && type_valueless(conc(d->let.resolved_type)))
            DA_APPEND(g_runtime_globals, g_rg_n, g_rg_cap, d);
        else
            emit_global(d);
    }

    /* Functions */
    bool has_main = false;
    SrcLoc main_def = { 0 };
    ExprList lambdas = { 0 };
    for (int i = 0; i < n; i++) {
        Decl *d = all[i];
        if (d->kind != DECL_LET || is_generic(d)) continue;
        if (d->let.init) collect_lambdas(d->let.init, &lambdas);
        if (!decl_is_function(d)) continue;
        Expr *fn = d->let.init;
        FnSpec f = { 0 };
        f.params = fn->func.params;
        f.nparams = fn->func.param_count;
        f.body = fn->func.body;
        f.body_count = fn->func.body_count;
        f.self_tail = fn->func.has_self_tail;
        f.disp = d->let.name;
        f.def = d->loc;
        if (!unit && !d->let.is_module_member && strcmp(d->let.name, "main") == 0) {
            f.sym = "fc_main";
            f.is_main = true;
            f.ret = type_int32();
            has_main = true;
            main_def = d->loc;
        } else {
            f.sym = d->let.codegen_name ? d->let.codegen_name : d->let.name;
            f.ret = d->let.resolved_type->func.return_type;
            f.has_ctx = true;
        }
        emit_function(&f);
    }
    for (int i = 0; i < lambdas.count; i++) {
        /* The top-level function's own literal is not a lifted lambda. */
        emit_lambda(lambdas.items[i]);
    }
    free(lambdas.items);

    /* Generic instances (a unit's new ones) */
    for (int mi = unit ? unit->mono_first : 0; mi < mono->count; mi++) {
        MonoInstance *inst = &mono->entries[mi];
        if (inst->decl_kind != DECL_LET || !inst->template_decl) continue;
        Decl *tmpl = inst->template_decl;
        if (!tmpl->let.init || tmpl->let.init->kind != EXPR_FUNC) continue;
        Expr *fn = tmpl->let.init;
        SubstCtx subst;
        enter_instance(inst, &subst);
        FnSpec f = { 0 };
        f.sym = inst->mangled_name;
        f.params = fn->func.params;
        f.nparams = fn->func.param_count;
        f.ret = fn->type->func.return_type;
        f.has_ctx = true;
        f.body = fn->func.body;
        f.body_count = fn->func.body_count;
        f.self_tail = fn->func.has_self_tail;
        f.def = tmpl->loc;
        f.dbg_name = tmpl->let.name;
        if (g_backtraces) {     /* name<T1, T2> */
            const char *disp = arena_sprintf(g_arena, "%s<", tmpl->let.name);
            for (int j = 0; j < inst->type_param_count; j++) {
                const char *tn = type_name(inst->type_args[j]);
                disp = arena_sprintf(g_arena, "%s%s%s", disp, j ? ", " : "", tn ? tn : "?");
            }
            f.disp = arena_sprintf(g_arena, "%s>", disp);
        }
        emit_function(&f);
        ExprList il = { 0 };
        for (int j = 0; j < fn->func.body_count; j++) collect_lambdas(fn->func.body[j], &il);
        for (int j = 0; j < il.count; j++) emit_lambda(il.items[j]);
        free(il.items);
        leave_instance();
    }

    if (unit) emit_unit_runner(unit->runner);
    else if (has_main) emit_c_main(main_def);

    /* The value the unit binds: its one non-function binding. */
    if (unit) {
        unit->desc = NULL;
        unit->desc_len = 0;
        if (n == 1 && all[0]->kind == DECL_LET && !decl_is_function(all[0]) &&
            !type_valueless(conc(all[0]->let.resolved_type))) {
            Buf b = { 0 };
            desc_type(&b, all[0]->let.resolved_type, 0);
            unit->desc = (unsigned char *)b.p;
            unit->desc_len = (int)b.len;
        }
    }

    /* Helpers requested along the way, which may request more. */
    int done_eq = 0, done_tr = 0, done_cw = 0, done_hash = 0, done_cmp = 0;
    while (done_eq < g_eq_n || done_hash < g_hash_n || done_cmp < g_cmp_n ||
           done_tr < g_tramp_n || done_cw < g_cwrap_n) {
        while (done_cw < g_cwrap_n) emit_cwrap(g_cwraps[done_cw++]);
        while (done_tr < g_tramp_n) emit_trampoline(&g_tramps[done_tr++]);
        while (done_eq < g_eq_n) {      /* a copy: emitting it may grow the list */
            EqHelper h = g_eqs[done_eq++];
            emit_eq_helper(&h);
        }
        while (done_hash < g_hash_n) {
            EqHelper h = g_hashes[done_hash++];
            emit_hash_helper(&h);
        }
        while (done_cmp < g_cmp_n) {
            EqHelper h = g_cmps[done_cmp++];
            emit_cmp_helper(&h);
        }
    }
    if (g_need_hash_bytes) emit_hash_bytes_helper();

    if (g_need_put_msg) emit_put_msg_helper();
    if (g_backtraces) emit_backtrace_helper();
    if (g_debug) dbg_gdb_script("fc_printers", GDB_PRINTERS);

    int shim_len = 0;
    char *shim = build_shim(&shim_len);

    /* The object file. */
    char cwd[4096];
    asm_finish(&g_text, getcwd(cwd, sizeof cwd) ? cwd : NULL, "fcc");
    if (shim) {
        char *err = NULL;
        if (!obj_merge(obj, (const unsigned char *)shim, (size_t)shim_len, &err))
            diag_error_simple("native backend: cannot merge the C shim: %s", err);
        free(err);
        free(shim);
    }

done:
    asm_free();
    code_free(&g_fnbody); code_free(&g_cold); code_free(&g_text);
    hmap_free(&g_locals); hmap_free(&g_reg_locals); hmap_free(&g_addr_taken); hmap_free(&g_fconsts); hmap_free(&g_strings); hmap_free(&g_strhdrs); hmap_free(&g_fnvals);
    hmap_free(&g_layouts); hmap_free(&g_files); hmap_free(&g_probe); hmap_free(&g_probed_layouts);
    hmap_free(&g_dbg_types);
    free(g_dbg_open); g_dbg_open = NULL; g_dbg_nopen = g_dbg_capopen = 0;
    g_file_count = 0;
    g_errnames_label = 0;
    free(g_spills); g_spills = NULL; g_spill_cap = 0;
    free(g_eqs); g_eqs = NULL; g_eq_n = g_eq_cap = 0;
    free(g_hashes); g_hashes = NULL; g_hash_n = g_hash_cap = 0;
    free(g_cmps); g_cmps = NULL; g_cmp_n = g_cmp_cap = 0;
    g_need_hash_bytes = false;
    g_need_put_msg = false;
    free(g_tramps); g_tramps = NULL; g_tramp_n = g_tramp_cap = 0;
    free(g_cwraps); g_cwraps = NULL; g_cwrap_n = g_cwrap_cap = 0;
    free(g_runtime_globals); g_runtime_globals = NULL; g_rg_n = g_rg_cap = 0;
    free(g_bk_labels); g_bk_labels = NULL; g_bk_n = g_bk_cap = 0;
    free(g_traces); g_traces = NULL; g_ntraces = g_traces_cap = 0;
    hmap_free(&g_shim_used);
    buf_free(&g_inline_asm); g_inline_asm = (Buf){0};
    g_inline_asm_n = 0;
    free_cenv();
    if (env_all != all) free(env_all);
    free(all);
}

void x86gen_emit(Program *prog, Obj *obj, MonoTable *mono,
                 Arena *arena, InternTable *intern, SymbolTable *symtab,
                 const char *const *include_dirs, int ninclude_dirs, bool backtraces,
                 bool debug) {
    g_debug = debug;
    emit_program(prog, obj, mono, arena, intern, symtab, include_dirs, ninclude_dirs,
                 backtraces, NULL);
    g_debug = false;
}

void x86gen_emit_unit(Program *prog, Obj *obj, MonoTable *mono,
                      Arena *arena, InternTable *intern, SymbolTable *symtab,
                      const char *const *include_dirs, int ninclude_dirs, X86Unit *unit) {
    emit_program(prog, obj, mono, arena, intern, symtab, include_dirs, ninclude_dirs,
                 false, unit);
}

#endif /* Linux x86-64 */
