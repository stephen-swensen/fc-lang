#include "facts.h"
#include "pass1.h"
#include <string.h>

/* ---- Values ---- */

/* A null-sentinel option (T*?, any*?, cstr?) represents none as a null pointer,
 * so some(p) over a null p is indistinguishable from none. pass2 rejects a
 * provably-null payload and, in a constant initializer, any payload not
 * provably non-null; codegen elides the runtime null-guard for a provably
 * non-null one.
 *
 * Both predicates lean toward emitting the guard: anything uncertain (params,
 * field reads, call results, extern returns) is false from both. */
bool ptr_value_provably_nonnull(const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EXPR_UNARY_PREFIX:
        /* &x / &fn: the address of a binding, element, or function is never
         * null. */
        return e->unary_prefix.op == TOK_AMP;
    case EXPR_UNARY_POSTFIX:
        /* p!: unwrap yields the some-payload, which for a pointer option is
         * non-null (some(null) is itself rejected or guarded), and alloc(...)!
         * is malloc-checked. Only reached here when the result is
         * pointer-typed. p? makes the same null test before yielding, so it
         * counts too. */
        return e->unary_postfix.op == TOK_BANG ||
               e->unary_postfix.op == TOK_QUESTION;
    case EXPR_CSTRING_LIT:
        /* c"..." points into static storage. */
        return true;
    case EXPR_CAST:
        /* (T*) <nonzero usize literal>, e.g. a fixed MMIO address. (A bare
         * fixed-width int literal never reaches here: pass2 rejects int<->ptr
         * casts that don't go through usize/isize.) */
        if (e->cast.operand && e->cast.operand->kind == EXPR_INT_LIT)
            return e->cast.operand->int_lit.value != 0;
        /* A function's C function pointer. */
        if (fn_static_target(e->cast.operand)) return true;
        /* A widening / const-add cast preserves the operand's null-status. */
        return ptr_value_provably_nonnull(e->cast.operand);
    default:
        return false;
    }
}

bool ptr_value_provably_null(const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EXPR_DEFAULT:
        /* default(T*) / default(any*) zero-init to NULL. (default(T*?) is an
         * EXPR_DEFAULT with an option target: that is none, not a some, and
         * never reaches some().) */
        return e->default_expr.target &&
               (e->default_expr.target->kind == TYPE_POINTER ||
                e->default_expr.target->kind == TYPE_ANY_PTR ||
                e->default_expr.target->kind == TYPE_C_FUNC);
    case EXPR_CAST:
        /* (T*) 0usize: a pointer-width integer-literal zero cast to pointer.
         * (Bare (T*) 0 is rejected in pass2; only the usize form reaches here.) */
        if (e->cast.operand && e->cast.operand->kind == EXPR_INT_LIT)
            return e->cast.operand->int_lit.value == 0;
        return ptr_value_provably_null(e->cast.operand);
    default:
        return false;
    }
}

const Expr *error_const_literal(const Expr *e) {
    if (!e) return NULL;
    const Symbol *s = NULL;
    if (e->kind == EXPR_FIELD) s = e->field.resolved_member;
    else if (e->kind == EXPR_IDENT) s = e->ident.resolved_sym;
    if (!s || s->kind != DECL_LET || !s->decl || !s->parent || !s->parent->decl)
        return NULL;
    const Decl *pd = s->parent->decl;
    if (pd->kind != DECL_MODULE || !pd->module.is_error_group) return NULL;
    return s->decl->let.init;  /* the assigned EXPR_INT_LIT (patched by pass1) */
}

/* The integer pair, for the err(T, code) zero-code guard: a code of 0 is the
 * ok tag, so it cannot be an error. Same conservatism as the pointer pair:
 * anything uncertain is false from both and gets a runtime guard. Negation
 * preserves zero-ness (including INT_MIN), so unary minus recurses. */
bool int_value_provably_nonzero(const Expr *e) {
    if (!e) return false;
    /* A declared error constant is non-zero: pass1 numbers them from
     * FC_ERROR_CODE_BASE (65536). */
    {
        const Expr *lit = error_const_literal(e);
        if (lit) return lit->int_lit.value != 0;
    }
    switch (e->kind) {
    case EXPR_INT_LIT: return e->int_lit.value != 0;
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op == TOK_MINUS)
            return int_value_provably_nonzero(e->unary_prefix.operand);
        return false;
    case EXPR_CAST: return int_value_provably_nonzero(e->cast.operand);
    default: return false;
    }
}

bool int_value_provably_zero(const Expr *e) {
    if (!e) return false;
    {
        const Expr *lit = error_const_literal(e);
        if (lit) return lit->int_lit.value == 0;  /* never true once codes are assigned */
    }
    switch (e->kind) {
    case EXPR_INT_LIT: return e->int_lit.value == 0;
    case EXPR_DEFAULT:
        /* default(<integer type>) is 0 */
        return e->default_expr.target && type_is_integer(e->default_expr.target);
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op == TOK_MINUS)
            return int_value_provably_zero(e->unary_prefix.operand);
        return false;
    case EXPR_CAST: return int_value_provably_zero(e->cast.operand);
    default: return false;
    }
}

/* ---- Interpolation formats ---- */

void interp_seg_spec(const InterpSegment *seg, InterpSpec *out) {
    if (seg->is_literal) {
        memset(out, 0, sizeof *out);
        out->precision = -1;
        return;
    }
    interp_spec_scan(seg->text, out);
}

/* True when an integer conversion renders its operand as unsigned. `%u %x %X %o`
 * always do: they print the operand's bit pattern, negatives included.
 * `%d`/`%i` print the operand's value, so they render unsigned when the
 * operand's own type is unsigned. The spec's format table gives `%d` "all
 * integer types", and a u64 passed through `long long` would print `u64.max`
 * as -1 (by an implementation-defined conversion). The format-string emitter
 * and the argument emitter both ask here, so the conversion character and the
 * argument's cast agree. */
bool interp_conv_is_unsigned(char conv, Type *t) {
    switch (conv) {
    case 'u': case 'x': case 'X': case 'o': return true;
    case 'd': case 'i': return t && type_is_unsigned(t);
    default: return false;
    }
}

/* Bytes a literal segment contributes to the formatted output: a backslash
 * escape (`\%` included) counts as the single byte it denotes. */
static int interp_literal_len(const InterpSegment *seg) {
    return decode_str_lit(seg->text, seg->text_length, NULL);
}

/* Upper bound on the bytes a non-string conversion can emit, for buffer sizing.
 * A field width is a minimum, not a maximum, so it can only widen the bound;
 * flags may add a sign, a space, or a `#` prefix. */
static int64_t interp_numeric_bound(Type *t, const InterpSpec *sp) {
    char conv = sp->conversion;
    int64_t explicit_width = sp->width, explicit_prec = sp->precision;
    int64_t bound;
    switch (conv) {
    case 'd': case 'i': case 'u':
        switch (t ? t->kind : 0) {
        case TYPE_INT8: bound = 4; break;
        case TYPE_UINT8: bound = 3; break;
        case TYPE_INT16: bound = 6; break;
        case TYPE_UINT16: bound = 5; break;
        case TYPE_INT32: bound = 11; break;
        case TYPE_UINT32: bound = 10; break;
        case TYPE_INT64: bound = 20; break;
        case TYPE_UINT64: bound = 20; break;
        default: bound = 20; break;
        }
        break;
    case 'x': case 'X':
        switch (t ? t->kind : 0) {
        case TYPE_INT8: case TYPE_UINT8: bound = 2; break;
        case TYPE_INT16: case TYPE_UINT16: bound = 4; break;
        case TYPE_INT32: case TYPE_UINT32: bound = 8; break;
        case TYPE_INT64: case TYPE_UINT64: bound = 16; break;
        default: bound = 16; break;
        }
        break;
    case 'o':
        switch (t ? t->kind : 0) {
        case TYPE_INT8: case TYPE_UINT8: bound = 3; break;
        case TYPE_INT16: case TYPE_UINT16: bound = 6; break;
        case TYPE_INT32: case TYPE_UINT32: bound = 11; break;
        case TYPE_INT64: case TYPE_UINT64: bound = 22; break;
        default: bound = 22; break;
        }
        break;
    case 'f': {
        /* A %f field width is a minimum, not a maximum: the integer part can
         * have as many digits as the type's largest value (DBL_MAX is about
         * 1.8e308, so 309 digits; FLT_MAX is about 3.4e38, so 39). The budget
         * covers sign + integer digits + '.' + fraction (default precision 6). */
        int int_digits = (t && t->kind == TYPE_FLOAT32) ? 39 : 309;
        int64_t prec = explicit_prec >= 0 ? explicit_prec : 6;
        bound = 1 + int_digits + 1 + prec;
        break;
    }
    case 'e': case 'E': case 'g': case 'G': {
        /* Scientific/shortest forms are bounded by precision, not the exponent:
         * sign + leading digit + '.' + prec mantissa digits + 'e+ddd' (or
         * 'e-ddd'). */
        int64_t prec = explicit_prec >= 0 ? explicit_prec : 6;
        bound = 9 + prec;
        break;
    }
    case 'c': bound = 1; break;
    case 'p': bound = 18; break;
    default: bound = 24; break;
    }
    /* On an integer conversion a precision is a minimum digit count, so it can
     * push the output past what the type's magnitude alone needs: `%.20d{5}`
     * writes twenty digits from an i32 whose own bound is 11. (The float cases
     * above already include their precision; pass2 rejects a precision on
     * %c/%p.) Without this the buffer is too small and snprintf clips the
     * result.
     *
     * The per-type bounds above are whole-field widths that include a minus
     * sign where one can appear, so a precision that replaces them must budget
     * that byte itself: `%.20d{-5}` writes 21. Only a signed rendering needs
     * it; `%.20x` of a negative prints the bit pattern with no sign. */
    switch (conv) {
    case 'd': case 'i': case 'u': case 'x': case 'X': case 'o':
        if (explicit_prec > 0) {
            int64_t need = explicit_prec + (interp_conv_is_unsigned(conv, t) ? 0 : 1);
            if (need > bound) bound = need;
        }
        break;
    default: break;
    }
    if (sp->plus) bound++;
    if (sp->space) bound++;
    if (sp->hash) bound += 2;
    if (explicit_width > bound) bound = explicit_width;
    return bound;
}

/* One segment's share of an interpolation's byte budget. `t` is the segment
 * operand's type as the caller sees it: codegen passes the instance's, so a %T
 * of a type variable budgets the bound type's name. */
InterpSegBudget interp_seg_budget(InterpSegment *seg, Type *t) {
    if (seg->is_literal)
        return (InterpSegBudget){ false, interp_literal_len(seg) };
    if (seg->conversion == 'T')
        return (InterpSegBudget){ false, (int64_t)strlen(type_name(t)) };
    InterpSpec sp;
    interp_seg_spec(seg, &sp);
    if (interp_seg_is_string(seg, t)) {
        /* Precision is a hard maximum; width is a minimum field. */
        if (sp.precision >= 0)
            return (InterpSegBudget){ false, sp.precision > sp.width ? sp.precision : sp.width };
        return (InterpSegBudget){ true, sp.width };
    }
    return (InterpSegBudget){ false, interp_numeric_bound(t, &sp) };
}

bool interp_seg_is_string(const InterpSegment *seg, Type *t) {
    return !seg->is_literal && seg->conversion == 's' && t &&
           (is_str_type(t) || is_cstr_type(t));
}

InterpPiece interp_piece(InterpSegment *segs, int count, int from, Type *(*resolve)(Type *)) {
    InterpPiece p = { .end = from };
    for (; p.end < count; p.end++) {
        InterpSegment *seg = &segs[p.end];
        Type *t = seg->is_literal ? NULL : resolve(seg->expr->type);
        if (interp_seg_is_string(seg, t)) break;
        if (!seg->is_literal && seg->conversion != 'T') p.formats = true;
        p.share += interp_seg_budget(seg, t).bytes;
    }
    return p;
}

char *interp_printf_conversion(const InterpSegment *seg, Type *t) {
    InterpConvClass cls;
    if (!interp_conv_class(seg->conversion, &cls) || cls != CONV_INTEGER)
        return str_sprintf("%%%.*s", seg->text_length, seg->text);
    char conv = seg->conversion;
    if ((conv == 'd' || conv == 'i') && interp_conv_is_unsigned(conv, t)) conv = 'u';
    return str_sprintf("%%%.*sll%c", seg->text_length - 1, seg->text, conv);
}

/* If the interpolation's byte budget is a compile-time constant (no segment
 * contributes a runtime string length), store it in *out_size and return true.
 * It is the sum the emitted _flen computes, since both take each segment's
 * share from interp_seg_budget. `resolve` maps an operand's type to the one
 * the caller sees (NULL: as written). */
bool interp_const_buffer_size(Expr *e, Type *(*resolve)(Type *), int64_t *out_size) {
    int64_t total = 0;
    for (int i = 0; i < e->interp_string.segment_count; i++) {
        InterpSegment *seg = &e->interp_string.segments[i];
        Type *t = seg->is_literal ? NULL : seg->expr->type;
        if (t && resolve) t = resolve(t);
        InterpSegBudget b = interp_seg_budget(seg, t);
        if (b.runtime) return false;
        total += b.bytes;
    }
    *out_size = total;
    return true;
}

bool interp_is_runtime_sized(const Expr *e) {
    int64_t dummy = 0;
    return !interp_const_buffer_size((Expr *)e, NULL, &dummy);
}

int interp_bounded_copy_prec(const Expr *e, Type *(*resolve)(Type *)) {
    if (!e->interp_string.is_cstr || e->interp_string.wrapped) return -1;
    const InterpSegment *only = NULL;
    for (int i = 0; i < e->interp_string.segment_count; i++) {
        const InterpSegment *seg = &e->interp_string.segments[i];
        if (seg->is_literal && seg->text_length == 0) continue;
        if (only) return -1;
        only = seg;
    }
    if (!only || only->is_literal || only->conversion != 's') return -1;
    Type *t = only->expr->type;
    if (t && resolve) t = resolve(t);
    if (!t || !is_str_type(t)) return -1;
    InterpSpec sp;
    interp_seg_spec(only, &sp);
    if (sp.minus || sp.plus || sp.space || sp.hash || sp.zero || sp.width != 0)
        return -1;
    return (int)sp.precision;
}

/* A node's type in the governing context (see facts_guard_governs). */
static Type *gov_type(Type *t, Type *(*resolve)(Type *)) {
    return t && resolve ? resolve(t) : t;
}

/* Whether some instantiation of `t` is an integer (a signed one): `t` itself,
 * or a type variable, which may become one. Casts from or to a type variable
 * are invalid, so the cast arms below never see one. */
static bool maybe_integer(Type *t) {
    return t && (type_is_integer(t) || t->kind == TYPE_TYPE_VAR);
}

static bool maybe_signed(Type *t) {
    return t && (type_is_signed(t) || t->kind == TYPE_TYPE_VAR);
}

static bool is_slice(Type *t) {
    return t && t->kind == TYPE_SLICE;
}

const StructField *facts_bits_field(Type *st, const char *name) {
    return type_is_bits_struct(st) ? type_struct_field(st, name) : NULL;
}

bool facts_bits_store_checked(const StructField *f, const Expr *value) {
    if (!f || !f->type || f->type->kind == TYPE_BOOL) return false;
    int tw = type_fixed_int_bits(f->type);
    if (f->bit_hi - f->bit_lo >= tw) return false;
    return value->kind != EXPR_INT_LIT && value->kind != EXPR_CHAR_LIT;
}

/* The struct a field access reads from, in the governing context. */
static Type *field_container(const Expr *f, Type *(*resolve)(Type *)) {
    if (f->kind != EXPR_FIELD && f->kind != EXPR_DEREF_FIELD) return NULL;
    Type *t = gov_type(f->field.object->type, resolve);
    if (t && f->kind == EXPR_DEREF_FIELD && t->kind == TYPE_POINTER)
        t = gov_type(t->pointer.pointee, resolve);
    return t;
}

bool facts_lvalue_in_packed(const Expr *e, Type *(*resolve)(Type *)) {
    while (e && (e->kind == EXPR_FIELD || e->kind == EXPR_DEREF_FIELD)) {
        if (type_is_packed_struct(field_container(e, resolve))) return true;
        if (e->kind == EXPR_DEREF_FIELD) return false;
        e = e->field.object;
    }
    return false;
}

bool facts_guard_governs(const Expr *e, Type *(*resolve)(Type *)) {
    switch (e->kind) {
    case EXPR_ASSIGN: { /* a bit field's range check */
        const Expr *t = e->assign.target;
        return facts_bits_store_checked(
            facts_bits_field(field_container(t, resolve), t->field.name), e->assign.value);
    }
    case EXPR_STRUCT_LIT: {
        Type *st = gov_type(e->type, resolve);
        for (int i = 0; type_is_bits_struct(st) && i < e->struct_lit.field_count; i++)
            if (facts_bits_store_checked(facts_bits_field(st, e->struct_lit.fields[i].name),
                                         e->struct_lit.fields[i].value))
                return true;
        return false;
    }
    case EXPR_CAST: {   /* float-to-int saturation */
        Type *from = gov_type(e->cast.operand->type, resolve);
        return from && type_is_float(from) && e->cast.target &&
               type_is_integer(e->cast.target);
    }
    case EXPR_BINARY:   /* integer divide/modulo: the zero check (MIN / -1 is
                           on the overflow axis, and always handled) */
        return (e->binary.op == TOK_SLASH || e->binary.op == TOK_PERCENT) &&
               maybe_integer(gov_type(e->type, resolve));
    case EXPR_INDEX:    /* slice bounds check */
        return is_slice(gov_type(e->index.object->type, resolve));
    case EXPR_SLICE:    /* subslice bounds check */
        return is_slice(gov_type(e->slice.object->type, resolve));
    default:
        return false;
    }
}

bool facts_overflow_governs(const Expr *e, Type *(*resolve)(Type *)) {
    switch (e->kind) {
    case EXPR_BINARY: {
        Type *t = gov_type(e->type, resolve);
        if (e->binary.op == TOK_PLUS || e->binary.op == TOK_MINUS ||
            e->binary.op == TOK_STAR)
            return maybe_integer(t);     /* unsigned wrap is trapped too */
        if (e->binary.op == TOK_SLASH)
            return maybe_signed(t);      /* MIN / -1; unsigned `/` and `%` never overflow */
        return false;
    }
    case EXPR_UNARY_PREFIX:              /* MIN negation */
        return e->unary_prefix.op == TOK_MINUS &&
               maybe_signed(gov_type(e->type, resolve));
    case EXPR_CAST: {
        /* A lossy integer narrowing (an enum narrows as its repr). float-to-int
         * is not here: its saturation is on the guard axis, because the C
         * conversion is undefined out of range. */
        Type *from = type_enum_underlying(gov_type(e->cast.operand->type, resolve));
        Type *to = e->cast.target;
        return from && to && type_is_integer(from) && type_is_integer(to) &&
               !type_can_widen(from, to);
    }
    default:
        return false;
    }
}

/* The static function a global or module member names, reached as `e`. */
static const Expr *symbol_static_target(const Expr *e, const Symbol *s) {
    if (!s || !s->decl) return e;   /* a top-level function with no symbol record */
    const Decl *d = s->decl;
    if (d->kind == DECL_EXTERN)
        return d->ext.type && d->ext.type->kind == TYPE_FUNC &&
               !d->ext.type->func.is_variadic ? e : NULL;
    if (decl_is_function(d)) return e;
    if (d->kind == DECL_LET && !d->let.is_mut && d->let.static_fn)
        return fn_static_target(d->let.static_fn);
    return NULL;
}

const Expr *fn_static_target(const Expr *e) {
    if (!e || !e->type || e->type->kind != TYPE_FUNC) return NULL;
    switch (e->kind) {
    case EXPR_FUNC:
        return e->func.capture_count == 0 && e->func.lifted_name ? e : NULL;
    case EXPR_FN_INST:
        return e;
    case EXPR_IDENT:
        if (e->ident.is_local)
            return e->ident.static_fn ? fn_static_target(e->ident.static_fn) : NULL;
        return symbol_static_target(e, e->ident.resolved_sym);
    case EXPR_FIELD:
        return e->field.codegen_name ? symbol_static_target(e, e->field.resolved_member) : NULL;
    default:
        return NULL;
    }
}

Type *instance_arg_target(const Expr *call, int i) {
    const Expr *func = call->call.func;
    const Symbol *callee = call->call.resolved_callee;
    if (callee && callee->is_generic) return NULL;
    if (func->kind == EXPR_FIELD && func->field.is_variant_constructor) return NULL;
    Type *ft = func->type;
    if (!ft || (ft->kind != TYPE_FUNC && ft->kind != TYPE_C_FUNC) || i >= ft->func.param_count) return NULL;
    return ft->func.param_types[i];
}

/* ---- Lengths ---- */

bool length_literal_value(const Expr *len, int64_t *out) {
    if (!len) return false;
    if (len->kind == EXPR_INT_LIT) {
        if (len->int_lit.out_of_range) return false;
        *out = (int64_t)len->int_lit.value;
        return true;
    }
    if (len->kind != EXPR_CAST || !length_literal_value(len->cast.operand, out))
        return false;
    int w = type_fixed_int_bits(len->cast.target);
    if (w == 0) return false;
    *out = (int64_t)const_mask_extend((uint64_t)*out, w, type_is_signed(len->cast.target));
    return true;
}

CountRisk alloc_count_risk(const Expr *count) {
    Type *t = count->type;
    if (type_is_signed(t)) {
        int64_t v;
        return length_literal_value(count, &v) && v >= 0 ? COUNT_OK : COUNT_SIGNED;
    }
    if (t->kind != TYPE_UINT64 && t->kind != TYPE_USIZE) return COUNT_OK;
    /* (int64_t) keeps a small literal as it is and makes a huge one negative. */
    return count->kind == EXPR_INT_LIT && (int64_t)count->int_lit.value >= 0
        ? COUNT_OK : COUNT_UNSIGNED;
}

/* ---- Effects ---- */

static bool has_effects_child(Expr *child, void *ctx) {
    (void)ctx;
    return expr_has_side_effects(child);
}

bool expr_has_side_effects(Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    /* Nothing evaluated: leaves, and a lambda value, whose body runs only
     * when it is called. */
    case EXPR_INT_LIT: case EXPR_FLOAT_LIT: case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT: case EXPR_STRING_LIT: case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT: case EXPR_IDENT: case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF: case EXPR_TYPE_VAR_REF: case EXPR_DEFAULT:
    case EXPR_FUNC: case EXPR_FN_INST:
        return false;
    case EXPR_CALL: case EXPR_ASSIGN: case EXPR_ALLOC: case EXPR_FREE:
    case EXPR_ATOMIC_LOAD: case EXPR_ATOMIC_STORE: case EXPR_ATOMIC_RMW: case EXPR_ASM:
    case EXPR_ERR:   /* may abort via the zero-code guard */
        return true;
    /* Control flow and statements may contain anything. */
    case EXPR_IF: case EXPR_MATCH: case EXPR_LOOP: case EXPR_FOR:
    case EXPR_BREAK: case EXPR_CONTINUE: case EXPR_RETURN: case EXPR_BLOCK:
    case EXPR_LET: case EXPR_LET_DESTRUCT: case EXPR_ASSERT:
    case EXPR_STATIC_ASSERT: case EXPR_DEFER: case EXPR_IGNORE: case EXPR_ERROR:
    case EXPR_YIELD: case EXPR_YIELD_ALL:
        return true;
    case EXPR_UNARY_POSTFIX:
        /* x? may return early from the enclosing function; treat it as an
         * effect so argument-evaluation sequencing stays left-to-right. */
        if (e->unary_postfix.op == TOK_QUESTION) return true;
        return expr_any_child(e, has_effects_child, NULL);
    /* Operations with no effect of their own: an effect in an operand. */
    case EXPR_BINARY: case EXPR_UNARY_PREFIX: case EXPR_FIELD:
    case EXPR_DEREF_FIELD: case EXPR_INDEX: case EXPR_SLICE: case EXPR_CAST:
    case EXPR_BIT_CAST: case EXPR_HASH: case EXPR_ENUM_OF: case EXPR_GUARD: case EXPR_SOME:
    case EXPR_OK: case EXPR_ERROR_NAME: case EXPR_INTERP_STRING:
    case EXPR_STRUCT_LIT: case EXPR_TUPLE_LIT: case EXPR_ARRAY_LIT:
    case EXPR_SLICE_LIT:
        return expr_any_child(e, has_effects_child, NULL);
    }
    return true;
}

Expr *custom_allocator(Expr *operand) {
    return operand && operand->kind != EXPR_DEFAULT ? operand : NULL;
}

const Expr *skip_guards(const Expr *e) {
    while (e && e->kind == EXPR_GUARD) e = e->guard.body;
    return e;
}

const Symbol *const_place_global(const Expr *p) {
    p = skip_guards(p);
    const Symbol *s = p->kind == EXPR_IDENT ? p->ident.resolved_sym
                    : p->kind == EXPR_FIELD ? p->field.resolved_member : NULL;
    if (!s || !s->decl || s->decl->kind != DECL_LET || !decl_is_static(s->decl)) return NULL;
    /* `&f` of a function is its C function pointer, which is not this. */
    if (decl_is_function(s->decl) || fn_static_target(p)) return NULL;
    return s;
}

static bool const_place(const Expr *p, const Symbol **global, const Expr **backing) {
    p = skip_guards(p);
    const Symbol *s = const_place_global(p);
    if (s) {
        *global = s;
        return true;
    }
    if (p->kind == EXPR_FIELD && !p->field.resolved_member && !p->field.fixed_array_type &&
        p->field.object->type && p->field.object->type->kind == TYPE_STRUCT)
        return const_place(p->field.object, global, backing);
    if (p->kind != EXPR_INDEX || skip_guards(p->index.index)->kind != EXPR_INT_LIT) return false;
    const Expr *o = skip_guards(p->index.object);
    if (o->kind == EXPR_ARRAY_LIT) {
        *backing = o->array_lit.backing_of ? o->array_lit.backing_of : o;
        return true;
    }
    if (o->type && o->type->kind == TYPE_STRUCT && o->type->struc.is_tuple)
        return const_place(o, global, backing);
    if (o->kind == EXPR_FIELD && o->field.fixed_array_type && !o->field.resolved_member)
        return const_place(o->field.object, global, backing);
    return false;
}

bool const_address(const Expr *e, const Symbol **global, const Expr **backing) {
    const Symbol *g = NULL;
    const Expr *b = NULL;
    bool ok = e && e->kind == EXPR_UNARY_PREFIX && e->unary_prefix.op == TOK_AMP &&
              const_place(e->unary_prefix.operand, &g, &b);
    if (global) *global = ok ? g : NULL;
    if (backing) *backing = ok ? b : NULL;
    return ok;
}

static bool uses_alloca(Expr *e, void *unused) {
    if (e->kind == EXPR_FUNC) return false;     /* its own frame */
    if (e->kind == EXPR_ALLOC && e->alloc_expr.is_stack) return true;
    return expr_any_child(e, uses_alloca, unused);
}

bool facts_loop_allocas(Expr **body, int count) {
    for (int i = 0; i < count; i++)
        if (uses_alloca(body[i], NULL)) return true;
    return false;
}
