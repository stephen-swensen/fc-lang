#include "types.h"
#include "ast.h"    /* Expr: TYPE_CONST_EXPR carries a const-generic expression tree */
#include "pass1.h"  /* Symbol: mangle_type_name reads resolved_sym for the canonical base name */
#include <stdio.h>
#include <stdarg.h>

/* A rotating slot holding one finished type spelling.
 *
 * type_name() has no arena and no caller-frees contract, so its results live in
 * rotating storage: a returned pointer stays valid until that slot comes round
 * again, which is what lets `diag_error("%s vs %s", type_name(a), type_name(b))`
 * work. Each kind keeps its own small ring.
 *
 * A slot owns a heap string sized to the spelling, so a long name (a deep
 * wrap<wrap<...>>, a many-argument instantiation) is printed in full; a clipped
 * type name would not look broken, it would read as a different, plausible
 * type. The spelling is built in a private allocation and published only when
 * finished, so a nested type_name() call cannot overwrite the partly built
 * name of its caller (`pair<a<i32>, b<i32>, c<i32>, d<i32>>` makes enough
 * nested calls to wrap a ring mid-build). */
typedef struct { char *s; } TnSlot;

static const char *tn_publish(TnSlot *slots, int n, int *idx, char *owned) {
    TnSlot *slot = &slots[*idx];
    *idx = (*idx + 1) % n;
    free(slot->s);
    slot->s = owned;
    return owned;
}

#define TN_PUBLISH(nslots, owned) do {                  \
        static TnSlot _slots[nslots];                   \
        static int _idx = 0;                            \
        return tn_publish(_slots, (nslots), &_idx, (owned)); \
    } while (0)

/* Singleton primitive types */
static Type primitives[TYPE_COUNT];
static bool primitives_init = false;

static void init_primitives(void) {
    if (primitives_init) return;
    for (int i = 0; i < TYPE_COUNT; i++) {
        primitives[i].kind = (TypeKind)i;
    }
    primitives_init = true;
}

#define PRIM(name, kind_val) \
    Type *type_##name(void) { init_primitives(); return &primitives[kind_val]; }

PRIM(int8,    TYPE_INT8)
PRIM(int16,   TYPE_INT16)
PRIM(int32,   TYPE_INT32)
PRIM(int64,   TYPE_INT64)
PRIM(uint8,   TYPE_UINT8)
PRIM(uint16,  TYPE_UINT16)
PRIM(uint32,  TYPE_UINT32)
PRIM(uint64,  TYPE_UINT64)
PRIM(isize,   TYPE_ISIZE)
PRIM(usize,   TYPE_USIZE)
PRIM(float32, TYPE_FLOAT32)
PRIM(float64, TYPE_FLOAT64)
PRIM(bool,    TYPE_BOOL)
PRIM(void,    TYPE_VOID)
/* char is an alias for u8 per spec */
Type *type_char(void) { return type_uint8(); }
PRIM(any_ptr, TYPE_ANY_PTR)
PRIM(error,   TYPE_ERROR)
PRIM(never,   TYPE_NEVER)
PRIM(unresolved, TYPE_UNRESOLVED)

#undef PRIM

/* error = i32 with alias "error": the display type of declared error
 * constants and err-pattern bindings. Like str/cstr, the alias affects
 * type_name() output only, never equality or semantics: an error code is an
 * i32 everywhere. */
Type *type_error_code(void) {
    static Type error_code_type = {0};
    static bool init = false;
    if (!init) {
        error_code_type.kind = TYPE_INT32;
        error_code_type.alias = "error";
        init = true;
    }
    return &error_code_type;
}

/* str = u8[] with alias "str" */
Type *type_str(void) {
    static Type str_type = {0};
    static bool init = false;
    if (!init) {
        str_type.kind = TYPE_SLICE;
        str_type.alias = "str";
        str_type.slice.elem = type_uint8();
        init = true;
    }
    return &str_type;
}

/* cstr = u8* with alias "cstr" */
Type *type_cstr(void) {
    static Type cstr_type = {0};
    static bool init = false;
    if (!init) {
        cstr_type.kind = TYPE_POINTER;
        cstr_type.alias = "cstr";
        cstr_type.pointer.pointee = type_uint8();
        init = true;
    }
    return &cstr_type;
}

/* const str = const uint8[] */
Type *type_const_str(void) {
    static Type const_str_type = {0};
    static bool init = false;
    if (!init) {
        const_str_type.kind = TYPE_SLICE;
        const_str_type.alias = "str";
        const_str_type.is_const = true;
        const_str_type.slice.elem = type_uint8();
        init = true;
    }
    return &const_str_type;
}

/* const cstr = const uint8* */
Type *type_const_cstr(void) {
    static Type const_cstr_type = {0};
    static bool init = false;
    if (!init) {
        const_cstr_type.kind = TYPE_POINTER;
        const_cstr_type.alias = "cstr";
        const_cstr_type.is_const = true;
        const_cstr_type.pointer.pointee = type_uint8();
        init = true;
    }
    return &const_cstr_type;
}

bool type_is_const(Type *t) {
    return t && t->is_const;
}

Type *type_copy(Arena *a, Type *t) {
    if (!t) return NULL;
    Type *c = arena_alloc(a, sizeof(Type));
    *c = *t;
    return c;
}

/* Recursively copy a type tree, allocating fresh nodes for every constructor
 * (struct/union/pointer/slice/option/result/array/function/stub) and fresh
 * fields/variants/params arrays. Leaves that mono_resolve_type_names never
 * rewrites (primitive singletons, type vars, any*) are shared, as are
 * stub/struct/union type_args (read-only when computing a mangled name). The
 * copy isolates an instance's concrete_type, so the in-place name
 * canonicalization done by mono_resolve_type_names / discover_nested_types
 * does not mutate a subtree shared with a pass2 expression type or a generic
 * template.
 *
 * Termination: a type that refers to a generic struct (another or itself) in a
 * field holds a TYPE_STUB or a pointer to one (a name plus concrete type_args,
 * which are not recursed into), never the embedded definition; by-value
 * self-embedding is rejected as infinite-size. So the recursion is finite. */
Type *type_deep_copy(Arena *a, Type *t) {
    diag_stack_check_here();
    if (!t) return NULL;
    switch (t->kind) {
    case TYPE_STRUCT: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        int n = t->struc.field_count;
        c->struc.fields = arena_alloc(a, sizeof(StructField) * (size_t)(n > 0 ? n : 1));
        for (int i = 0; i < n; i++) {
            c->struc.fields[i] = t->struc.fields[i];
            c->struc.fields[i].type = type_deep_copy(a, t->struc.fields[i].type);
        }
        return c;
    }
    case TYPE_UNION: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        int n = t->unio.variant_count;
        c->unio.variants = arena_alloc(a, sizeof(UnionVariant) * (size_t)(n > 0 ? n : 1));
        for (int i = 0; i < n; i++) {
            c->unio.variants[i] = t->unio.variants[i];
            c->unio.variants[i].payload = type_deep_copy(a, t->unio.variants[i].payload);
        }
        return c;
    }
    case TYPE_POINTER: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        c->pointer.pointee = type_deep_copy(a, t->pointer.pointee);
        return c;
    }
    case TYPE_SLICE: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        c->slice.elem = type_deep_copy(a, t->slice.elem);
        return c;
    }
    case TYPE_OPTION: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        c->option.inner = type_deep_copy(a, t->option.inner);
        return c;
    }
    case TYPE_RESULT: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        c->result.inner = type_deep_copy(a, t->result.inner);
        return c;
    }
    case TYPE_FIXED_ARRAY: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        c->fixed_array.elem = type_deep_copy(a, t->fixed_array.elem);
        return c;
    }
    case TYPE_FUNC: case TYPE_C_FUNC: {
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        int n = t->func.param_count;
        c->func.param_types = arena_alloc(a, sizeof(Type*) * (size_t)(n > 0 ? n : 1));
        for (int i = 0; i < n; i++)
            c->func.param_types[i] = type_deep_copy(a, t->func.param_types[i]);
        c->func.return_type = type_deep_copy(a, t->func.return_type);
        return c;
    }
    case TYPE_STUB: {
        /* Fresh node so mangling its name can't corrupt a shared stub; type_args
         * are read-only for name computation, so they stay shared. */
        Type *c = arena_alloc(a, sizeof(Type));
        *c = *t;
        return c;
    }
    CASE_TYPE_PRIMITIVES:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    /* Primitive singletons, type vars, any*, error, never: never renamed. */
    return t;
}

/* Drop a top-level `const` (the inverse of type_make_const). Only
 * pointer/slice/any* carry the qualifier, so everything else is returned as
 * it is. */
Type *type_strip_const(Arena *a, Type *t) {
    if (!t || !t->is_const) return t;
    Type *c = arena_alloc(a, sizeof(Type));
    *c = *t;
    c->is_const = false;
    return c;
}

Type *type_make_const(Arena *a, Type *t) {
    if (!t) return NULL;
    if (t->is_const) return t;
    if (t->kind != TYPE_POINTER && t->kind != TYPE_SLICE && t->kind != TYPE_ANY_PTR) return t;
    Type *c = arena_alloc(a, sizeof(Type));
    *c = *t;
    c->is_const = true;
    return c;
}

bool is_str_type(Type *t) {
    return t && t->kind == TYPE_SLICE && t->slice.elem &&
           t->slice.elem->kind == TYPE_UINT8;
}

bool is_cstr_type(Type *t) {
    return t && t->kind == TYPE_POINTER && t->pointer.pointee &&
           t->pointer.pointee->kind == TYPE_UINT8;
}

bool type_is_error(Type *t) {
    return t && t->kind == TYPE_ERROR;
}

bool type_is_never(Type *t) {
    return t && t->kind == TYPE_NEVER;
}

bool type_is_unresolved(Type *t) {
    return t && t->kind == TYPE_UNRESOLVED;
}

Type *type_pointer(Arena *a, Type *pointee) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_POINTER;
    t->pointer.pointee = pointee;
    return t;
}

Type *type_slice(Arena *a, Type *elem) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_SLICE;
    t->slice.elem = elem;
    return t;
}

Type *type_option(Arena *a, Type *inner) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_OPTION;
    t->option.inner = inner;
    return t;
}

Type *type_seq_func(Arena *a, Type **params, int count, Type *elem) {
    Type *consumer = arena_alloc(a, sizeof(Type));
    *consumer = (Type){ .kind = TYPE_FUNC };
    consumer->func.param_types = arena_dup(a, &elem, 1, sizeof(Type *));
    consumer->func.param_count = 1;
    consumer->func.return_type = type_bool();
    Type *t = arena_alloc(a, sizeof(Type));
    *t = (Type){ .kind = TYPE_FUNC };
    t->func.param_types = arena_alloc(a, sizeof(Type *) * (size_t)(count + 1));
    if (count) memcpy(t->func.param_types, params, sizeof(Type *) * (size_t)count);
    t->func.param_types[count] = consumer;
    t->func.param_count = count + 1;
    t->func.return_type = type_bool();
    t->func.is_seq = true;
    return t;
}

Type *type_seq_func_elem(const Type *t) {
    if (!t || (t->kind != TYPE_FUNC && t->kind != TYPE_C_FUNC) || !t->func.is_seq) return NULL;
    return t->func.param_types[t->func.param_count - 1]->func.param_types[0];
}

int type_written_params(const Type *t) { return t->func.param_count - t->func.is_seq; }

Type *type_result(Arena *a, Type *inner) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_RESULT;
    t->result.inner = inner;
    return t;
}

Type *type_fixed_array(Arena *a, Type *elem, int64_t size) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_FIXED_ARRAY;
    t->fixed_array.elem = elem;
    t->fixed_array.size = size;
    return t;
}

bool type_is_integer(Type *t) {
    return t->kind >= TYPE_INT8 && t->kind <= TYPE_USIZE;
}

StructField *type_struct_field(const Type *t, const char *name) {
    if (!t || t->kind != TYPE_STRUCT) return NULL;
    for (int i = 0; i < t->struc.field_count; i++)
        if (t->struc.fields[i].name == name) return &t->struc.fields[i];
    return NULL;
}

UnionVariant *type_union_variant(const Type *t, const char *name) {
    if (!t || t->kind != TYPE_UNION) return NULL;
    for (int i = 0; i < t->unio.variant_count; i++)
        if (t->unio.variants[i].name == name) return &t->unio.variants[i];
    return NULL;
}

EnumVariant *type_enum_variant(const Type *t, const char *name) {
    if (!t || t->kind != TYPE_ENUM) return NULL;
    for (int i = 0; i < t->enu.variant_count; i++)
        if (t->enu.variants[i].name == name) return &t->enu.variants[i];
    return NULL;
}

Type **type_args_of(const Type *t, int *count) {
    switch ((int)t->kind) {
    case TYPE_STRUCT: *count = t->struc.type_arg_count; return t->struc.type_args;
    case TYPE_UNION:  *count = t->unio.type_arg_count;  return t->unio.type_args;
    case TYPE_STUB:   *count = t->stub.type_arg_count;  return t->stub.type_args;
    default:          *count = 0;                       return NULL;
    }
}

void type_stub_take_name(Type *stub, const Type *named) {
    const char *name, *qualified;
    switch ((int)named->kind) {
    case TYPE_STRUCT: name = named->struc.name; qualified = named->struc.qualified_name; break;
    case TYPE_UNION:  name = named->unio.name;  qualified = named->unio.qualified_name;  break;
    case TYPE_ENUM:   name = named->enu.name;   qualified = named->enu.qualified_name;   break;
    default: return;
    }
    if (!name || name == stub->stub.name) return;
    stub->stub.name = name;
    if (qualified) stub->stub.qualified_name = qualified;
}

bool type_is_bits_struct(Type *t) {
    return t && t->kind == TYPE_STRUCT && t->struc.bits_repr != NULL;
}

bool type_is_packed_struct(Type *t) {
    return t && t->kind == TYPE_STRUCT && t->struc.is_packed;
}

bool type_is_signed(Type *t) {
    return (t->kind >= TYPE_INT8 && t->kind <= TYPE_INT64) || t->kind == TYPE_ISIZE;
}

bool type_is_unsigned(Type *t) {
    return (t->kind >= TYPE_UINT8 && t->kind <= TYPE_UINT64) || t->kind == TYPE_USIZE;
}

bool type_is_float(Type *t) {
    return t->kind == TYPE_FLOAT32 || t->kind == TYPE_FLOAT64;
}

bool type_is_numeric(Type *t) {
    return type_is_integer(t) || type_is_float(t);
}

/* Structural equality of two const-generic expression trees (the restricted
 * node set pass2 normalizes to). Unknown node kinds compare unequal, which
 * only gives two spellings of the same value separate template-side
 * identities; instances fold to TYPE_CONST_INT before keying, so a concrete
 * instance is never split. */
static bool const_expr_eq(Expr *a, Expr *b) {
    if (a == b) return true;
    if (!a || !b || a->kind != b->kind) return false;
    switch (a->kind) {
    case EXPR_INT_LIT:      return a->int_lit.value == b->int_lit.value;
    case EXPR_BOOL_LIT:     return a->bool_lit.value == b->bool_lit.value;
    case EXPR_TYPE_VAR_REF: return a->type_var_ref.name == b->type_var_ref.name;
    case EXPR_UNARY_PREFIX: return a->unary_prefix.op == b->unary_prefix.op &&
                                   const_expr_eq(a->unary_prefix.operand, b->unary_prefix.operand);
    case EXPR_BINARY:       return a->binary.op == b->binary.op &&
                                   const_expr_eq(a->binary.left, b->binary.left) &&
                                   const_expr_eq(a->binary.right, b->binary.right);
    case EXPR_CAST:         return a->cast.target && b->cast.target &&
                                   a->cast.target->kind == b->cast.target->kind &&
                                   const_expr_eq(a->cast.operand, b->cast.operand);
    default: return false;
    }
}

/* Extract the name from a type for stub comparison purposes */
static const char *type_udt_name(Type *t) {
    if (t->kind == TYPE_STUB) return t->stub.name;
    if (t->kind == TYPE_STRUCT) return t->struc.name;
    if (t->kind == TYPE_UNION) return t->unio.name;
    if (t->kind == TYPE_ENUM) return t->enu.name;
    return NULL;
}

/* Type equality, with or without the const qualifiers on pointers, slices and
 * any*. Every other part of the comparison is the same for both. */
static bool types_equal(Type *a, Type *b, bool with_const) {
    if (a == b) return true;
    if (a->kind == TYPE_ERROR || b->kind == TYPE_ERROR) return true;
    if (a->kind != b->kind) {
        /* A stub might need to match a struct or union type (or vice versa). */
        const char *na = type_udt_name(a);
        const char *nb = type_udt_name(b);
        if (na && nb) return na == nb;  /* interned string comparison */
        return false;
    }
    diag_stack_check_here();
    bool const_ok = !with_const || a->is_const == b->is_const;
    switch (a->kind) {
    case TYPE_POINTER: return const_ok && types_equal(a->pointer.pointee, b->pointer.pointee, with_const);
    case TYPE_SLICE:   return const_ok && types_equal(a->slice.elem, b->slice.elem, with_const);
    case TYPE_ANY_PTR: return const_ok;
    case TYPE_OPTION:  return types_equal(a->option.inner, b->option.inner, with_const);
    case TYPE_RESULT:  return types_equal(a->result.inner, b->result.inner, with_const);
    case TYPE_FIXED_ARRAY:
        if (a->fixed_array.size_ref || b->fixed_array.size_ref) {
            if (!a->fixed_array.size_ref || !b->fixed_array.size_ref) return false;
            return type_eq(a->fixed_array.size_ref, b->fixed_array.size_ref) &&
                   types_equal(a->fixed_array.elem, b->fixed_array.elem, with_const);
        }
        return a->fixed_array.size == b->fixed_array.size &&
               types_equal(a->fixed_array.elem, b->fixed_array.elem, with_const);
    case TYPE_CONST_INT:  return a->const_int.value == b->const_int.value;
    case TYPE_CONST_EXPR: return const_expr_eq(a->const_expr.expr, b->const_expr.expr);
    case TYPE_STRUCT:
        /* Tuples compare structurally (arity + element types), independent of when
         * their canonical name gets interned. Named structs compare by interned name. */
        if (a->struc.is_tuple || b->struc.is_tuple) {
            if (!a->struc.is_tuple || !b->struc.is_tuple) return false;
            if (a->struc.field_count != b->struc.field_count) return false;
            for (int i = 0; i < a->struc.field_count; i++)
                if (!types_equal(a->struc.fields[i].type, b->struc.fields[i].type, with_const))
                    return false;
            return true;
        }
        return a->struc.name == b->struc.name;
    case TYPE_UNION:   return a->unio.name == b->unio.name;
    case TYPE_ENUM:    return a->enu.name == b->enu.name;
    case TYPE_STUB:    return a->stub.name == b->stub.name;
    case TYPE_TYPE_VAR: return a->type_var.name == b->type_var.name;
    case TYPE_FUNC: case TYPE_C_FUNC:
        if (a->func.param_count != b->func.param_count) return false;
        if (a->func.is_variadic != b->func.is_variadic) return false;
        for (int i = 0; i < a->func.param_count; i++)
            if (!types_equal(a->func.param_types[i], b->func.param_types[i], with_const))
                return false;
        if (a->func.is_seq != b->func.is_seq) return false;
        return types_equal(a->func.return_type, b->func.return_type, with_const);
    CASE_TYPE_PRIMITIVES:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return true;   /* primitives match by kind */
}

bool type_eq(Type *a, Type *b) { return types_equal(a, b, true); }
bool type_eq_ignore_const(Type *a, Type *b) { return types_equal(a, b, false); }

static const char *primitive_names[] = {
    [TYPE_INT8]    = "i8",
    [TYPE_INT16]   = "i16",
    [TYPE_INT32]   = "i32",
    [TYPE_INT64]   = "i64",
    [TYPE_UINT8]   = "u8",
    [TYPE_UINT16]  = "u16",
    [TYPE_UINT32]  = "u32",
    [TYPE_UINT64]  = "u64",
    [TYPE_ISIZE]   = "isize",
    [TYPE_USIZE]   = "usize",
    [TYPE_FLOAT32] = "f32",
    [TYPE_FLOAT64] = "f64",
    [TYPE_BOOL]    = "bool",
    [TYPE_VOID]    = "void",
    [TYPE_ANY_PTR] = "any*",
    [TYPE_FIXED_ARRAY] = NULL,   /* compound; handled in type_name() */
    [TYPE_ERROR]   = "<error>",
    [TYPE_NEVER]   = "never",
};

/* An operator as written: token_kind_name's spelling without its quotes. */
static char *append_op_spelling(char *acc, TokenKind op) {
    const char *q = token_kind_name(op);   /* "'+'" */
    int n = (int)strlen(q);
    return n > 2 && q[0] == '\'' ? str_appendf(acc, "%.*s", n - 2, q + 1)
                                  : str_appendf(acc, "%s", q);
}

/* Print a const-generic expression tree for diagnostics/hover: binary nodes
 * parenthesized ("('n * 2)"), matching the required source spelling. */
static char *const_expr_print(char *acc, Expr *e) {
    if (!e) return str_appendf(acc, "?");
    switch (e->kind) {
    case EXPR_INT_LIT:
        return str_appendf(acc, "%lld", (long long)e->int_lit.value);
    case EXPR_TYPE_VAR_REF:
        return str_appendf(acc, "%s", e->type_var_ref.name);
    case EXPR_BOOL_LIT:
        return str_appendf(acc, "%s", e->bool_lit.value ? "true" : "false");
    case EXPR_UNARY_PREFIX:
        acc = append_op_spelling(acc, e->unary_prefix.op);
        return const_expr_print(acc, e->unary_prefix.operand);
    case EXPR_BINARY: {
        acc = str_appendf(acc, "(");
        acc = const_expr_print(acc, e->binary.left);
        acc = str_appendf(acc, " ");
        acc = append_op_spelling(acc, e->binary.op);
        acc = str_appendf(acc, " ");
        acc = const_expr_print(acc, e->binary.right);
        return str_appendf(acc, ")");
    }
    case EXPR_CAST:
        acc = str_appendf(acc, "(%s) ", type_name(e->cast.target));
        return const_expr_print(acc, e->cast.operand);
    default:
        return str_appendf(acc, "?");
    }
}

/* `const` is a prefix in FC's type syntax while `*`, `[]`, and `[N]` are
 * suffixes, so a const-qualified inner type is parenthesized under a suffix:
 * `(const str)[]`, a slice whose elements are read-only strings, is a
 * different type from `const str[]`, a read-only slice of strings (spec:
 * "Const on the container, const on the element"). Printing both the same way would give diagnostics like
 * "expected const str[], got const str[]". Options and results need no
 * parens: `const` in an annotation distributes into them (`const str?` is the
 * option of `const str`), so there is no second reading to separate. */
static bool name_is_const_prefixed(const char *s) {
    return strncmp(s, "const ", 6) == 0;
}

/* A function type's name ends in its result type, which a suffix would bind
 * to: `((i32) -> i32)?` is not `(i32) -> i32?`. */
static bool name_is_function(const Type *t) {
    return t && (t->kind == TYPE_FUNC || t->kind == TYPE_C_FUNC);
}

static bool name_needs_parens(const Type *t, const char *s) {
    return name_is_const_prefixed(s) || name_is_function(t);
}

const char *type_name(Type *t) {
    if (!t) return "<null-type>";
    /* Handle const types */
    if (t->is_const) {
        if (is_str_type(t)) return "const str";
        if (is_cstr_type(t)) return "const cstr";
        if (t->kind == TYPE_ANY_PTR) return "const any*";
        if (t->kind == TYPE_POINTER) {
            const char *in = type_name(t->pointer.pointee);
            TN_PUBLISH(4, name_needs_parens(t->pointer.pointee, in) ? str_sprintf("const (%s)*", in)
                                                     : str_sprintf("const %s*", in));
        }
        if (t->kind == TYPE_SLICE) {
            const char *in = type_name(t->slice.elem);
            TN_PUBLISH(4, name_needs_parens(t->slice.elem, in) ? str_sprintf("const (%s)[]", in)
                                                     : str_sprintf("const %s[]", in));
        }
        return "const ?";
    }
    if (t->alias) return t->alias;
    if (is_str_type(t)) return "str";
    if (is_cstr_type(t)) return "cstr";
    switch (t->kind) {
    CASE_TYPE_PRIMITIVES:
        return primitive_names[t->kind];
    case TYPE_POINTER: {
        const char *in = type_name(t->pointer.pointee);
        TN_PUBLISH(4, name_needs_parens(t->pointer.pointee, in) ? str_sprintf("(%s)*", in)
                                                 : str_sprintf("%s*", in));
    }
    case TYPE_SLICE: {
        const char *in = type_name(t->slice.elem);
        TN_PUBLISH(4, name_needs_parens(t->slice.elem, in) ? str_sprintf("(%s)[]", in)
                                                 : str_sprintf("%s[]", in));
    }
    case TYPE_OPTION:
        TN_PUBLISH(4, str_sprintf(name_is_function(t->option.inner) ? "(%s)?" : "%s?",
                                  type_name(t->option.inner)));
    case TYPE_RESULT:
        TN_PUBLISH(4, str_sprintf(name_is_function(t->result.inner) ? "(%s)!" : "%s!",
                                  type_name(t->result.inner)));
    case TYPE_FIXED_ARRAY: {
        const char *in = type_name(t->fixed_array.elem);
        bool par = name_needs_parens(t->fixed_array.elem, in);
        if (t->fixed_array.size_ref)
            TN_PUBLISH(4, par ? str_sprintf("(%s)[%s]", in, type_name(t->fixed_array.size_ref))
                              : str_sprintf("%s[%s]", in, type_name(t->fixed_array.size_ref)));
        TN_PUBLISH(4, par ? str_sprintf("(%s)[%lld]", in, (long long)t->fixed_array.size)
                          : str_sprintf("%s[%lld]", in, (long long)t->fixed_array.size));
    }
    case TYPE_CONST_INT:
        TN_PUBLISH(4, str_sprintf("%lld", (long long)t->const_int.value));
    case TYPE_CONST_EXPR:
        TN_PUBLISH(4, const_expr_print(NULL, t->const_expr.expr));
    case TYPE_FUNC:
    case TYPE_C_FUNC: {
        char *buf = t->kind == TYPE_C_FUNC ? str_dup("extern ") : NULL;
        if (t->func.type_param_count > 0) {
            buf = str_appendf(buf, "<");
            for (int i = 0; i < t->func.type_param_count; i++)
                buf = str_appendf(buf, "%s%s", i ? ", " : "", t->func.type_params[i]);
            buf = str_appendf(buf, ">");
        }
        buf = str_appendf(buf, "(");
        for (int i = 0; i < type_written_params(t); i++)
            buf = str_appendf(buf, "%s%s", i ? ", " : "",
                              type_name(t->func.param_types[i]));
        if (t->func.is_variadic)
            buf = str_appendf(buf, "%s...", t->func.param_count > 0 ? ", " : "");
        if (t->func.is_seq)
            buf = str_appendf(buf, ") -> seq<%s>", type_name(type_seq_func_elem(t)));
        else
            buf = str_appendf(buf, ") -> %s", type_name(t->func.return_type));
        TN_PUBLISH(2, buf);
    }
    case TYPE_STRUCT: {
        if (t->struc.is_tuple) {
            char *buf = str_sprintf("{");
            for (int i = 0; i < t->struc.field_count; i++)
                buf = str_appendf(buf, "%s%s", i ? ", " : "",
                                  type_name(t->struc.fields[i].type));
            TN_PUBLISH(4, str_appendf(buf, "}"));
        }
        if (t->struc.type_arg_count > 0 && t->struc.qualified_name) {
            char *buf = str_sprintf("%s<", t->struc.qualified_name);
            for (int i = 0; i < t->struc.type_arg_count; i++)
                buf = str_appendf(buf, "%s%s", i ? ", " : "",
                                  type_name(t->struc.type_args[i]));
            TN_PUBLISH(4, str_appendf(buf, ">"));
        }
        if (t->struc.qualified_name) return t->struc.qualified_name;
        return t->struc.name;
    }
    case TYPE_UNION: {
        if (t->unio.type_arg_count > 0 && t->unio.qualified_name) {
            char *buf = str_sprintf("%s<", t->unio.qualified_name);
            for (int i = 0; i < t->unio.type_arg_count; i++)
                buf = str_appendf(buf, "%s%s", i ? ", " : "",
                                  type_name(t->unio.type_args[i]));
            TN_PUBLISH(4, str_appendf(buf, ">"));
        }
        if (t->unio.qualified_name) return t->unio.qualified_name;
        return t->unio.name;
    }
    case TYPE_ENUM:
        if (t->enu.qualified_name) return t->enu.qualified_name;
        return t->enu.name;
    case TYPE_STUB: {
        if (t->stub.qualified_name) return t->stub.qualified_name;
        return t->stub.name;
    }
    case TYPE_ANY_PTR:   return "any*";
    case TYPE_TYPE_VAR:  return t->type_var.name;
    case TYPE_ERROR:     return "<error>";
    case TYPE_NEVER:     return "never";
    case TYPE_UNRESOLVED: return "<unresolved>";
    case TYPE_COUNT:
        break;
    }
    return "?";
}

static bool widens_in_place(Type *from, Type *to, bool to_any);

/* Behind a read-only reference what is held may gain `const` too, at any
 * depth: `str[]` widens to `const (const str)[]`. No slot can be written
 * through the result, so nothing read-only can be stored where another holder
 * reads it as writable, which is C's `char**` -> `const char**` hole and why
 * `str[]` does not widen to `(const str)[]`. Dropping an element's `const` is
 * never a widen: `(const str)[]` read as a `const str[]` would hand out its
 * strings as writable. Only references and options of them gain it here: a
 * result's or a function's C type is another struct when its parts are, and
 * the elements stay where they are. */
static bool elem_gains_const(Type *from, Type *to) {
    if (!from || !to) return false;
    if (type_eq(from, to)) return true;
    if (from->kind != to->kind) return false;
    switch (from->kind) {
    case TYPE_POINTER: case TYPE_SLICE: case TYPE_ANY_PTR:
        return widens_in_place(from, to, false);
    case TYPE_OPTION:
        return elem_gains_const(from->option.inner, to->option.inner);
    default:
        return false;
    }
}
static bool widens_in_place(Type *from, Type *to, bool to_any);

/* A function widens to one of a type that promises less: it is called with
 * what `to` takes, so each of those must widen to its own parameter, and its
 * result to `to`'s. Only by adding `const`, which C says never changes how a
 * pointer is represented; it does not say so of `T*` and `void*`. */
static bool func_widens_in_place(Type *from, Type *to) {
    if (from->func.param_count != to->func.param_count ||
        from->func.is_variadic != to->func.is_variadic ||
        from->func.is_seq != to->func.is_seq ||
        from->func.type_param_count != to->func.type_param_count) return false;
    for (int i = 0; i < from->func.param_count; i++)
        if (!widens_in_place(to->func.param_types[i], from->func.param_types[i], false))
            return false;
    return widens_in_place(from->func.return_type, to->func.return_type, false);
}

/* A representation-preserving widen changes no bits: it only adds `const`, or
 * widens a typed pointer to `any*` (a plain pointer cast), and never changes a
 * value's size. These are the pointer/slice/`any*` cases of widening; the
 * numeric and float widenings below change a scalar's width. It is the only
 * widening that reaches inside a type: an option's or a result's payload, and
 * a function's parameters and result. A size-changing one there
 * (`i32?` -> `i64?`) would have to build another value. */
bool type_widen_repr_preserving(Type *from, Type *to) {
    return widens_in_place(from, to, true);
}

/* type_widen_repr_preserving, with `T*` -> `any*` only when `to_any`. */
static bool widens_in_place(Type *from, Type *to, bool to_any) {
    if (type_eq(from, to)) return true;
    if (from->kind == to->kind) {
        if (from->kind == TYPE_OPTION)
            return widens_in_place(from->option.inner, to->option.inner, to_any);
        if (from->kind == TYPE_RESULT)
            return widens_in_place(from->result.inner, to->result.inner, to_any);
        if (from->kind == TYPE_FUNC) return func_widens_in_place(from, to);
    }

    /* pointer/slice/any* -> const pointer/slice/any* */
    if (to->is_const) {
        if (from->kind == TYPE_POINTER && to->kind == TYPE_POINTER &&
            elem_gains_const(from->pointer.pointee, to->pointer.pointee))
            return true;
        if (from->kind == TYPE_SLICE && to->kind == TYPE_SLICE &&
            elem_gains_const(from->slice.elem, to->slice.elem))
            return true;
        if (from->kind == TYPE_ANY_PTR && to->kind == TYPE_ANY_PTR)
            return true;
    }

    /* T* -> any* (like C's T* -> void*), respecting const */
    if (to_any && to->kind == TYPE_ANY_PTR && from->kind == TYPE_POINTER) {
        /* const T* -> const any* and T* -> any* are fine; const T* -> any* is not */
        if (from->is_const && !to->is_const) return false;
        return true;
    }

    return false;
}

bool type_gains_const(Type *from, Type *to) {
    return widens_in_place(from, to, false);
}

bool type_c_func_of(Type *fn, Type *cfn) {
    if (!fn || !cfn || fn->kind != TYPE_FUNC || cfn->kind != TYPE_C_FUNC) return false;
    Type as_c = *fn;
    as_c.kind = TYPE_C_FUNC;
    return type_eq(&as_c, cfn);
}

bool type_can_widen(Type *from, Type *to) {
    if (from->kind == TYPE_ERROR || to->kind == TYPE_ERROR) return true;
    if (type_eq(from, to)) return true;

    /* Representation-preserving widens: const-add and T* -> any*, also inside
     * an option, a result or a function type. */
    if (type_widen_repr_preserving(from, to)) return true;

    /* A function to a C function pointer, also inside an option. */
    if (type_c_func_of(from, to)) return true;
    if (from->kind == TYPE_OPTION && to->kind == TYPE_OPTION &&
        type_c_func_of(from->option.inner, to->option.inner)) return true;

    TypeKind f = from->kind, t = to->kind;

    /* Integer -> float, where the float's significand holds every value of
     * the integer type exactly: f64 (53 bits) takes the integers up to 32
     * bits, f32 (24 bits) those up to 16. i64/u64 -> f64 and i32/u32 -> f32
     * can round, so they stay explicit. */
    if (t == TYPE_FLOAT64 && (f == TYPE_INT8 || f == TYPE_INT16 || f == TYPE_INT32 ||
                              f == TYPE_UINT8 || f == TYPE_UINT16 || f == TYPE_UINT32))
        return true;
    if (t == TYPE_FLOAT32 && (f == TYPE_INT8 || f == TYPE_INT16 ||
                              f == TYPE_UINT8 || f == TYPE_UINT16))
        return true;

    /* i8 -> i16, i32, i64 */
    if (f == TYPE_INT8)   return t == TYPE_INT16 || t == TYPE_INT32 || t == TYPE_INT64;
    /* i16 -> i32, i64 */
    if (f == TYPE_INT16)  return t == TYPE_INT32 || t == TYPE_INT64;
    /* i32 -> i64 */
    if (f == TYPE_INT32)  return t == TYPE_INT64;

    /* u8 -> u16, u32, u64, i16, i32, i64 */
    if (f == TYPE_UINT8)  return t == TYPE_UINT16 || t == TYPE_UINT32 || t == TYPE_UINT64 ||
                                 t == TYPE_INT16  || t == TYPE_INT32  || t == TYPE_INT64;
    /* u16 -> u32, u64, i32, i64 */
    if (f == TYPE_UINT16) return t == TYPE_UINT32 || t == TYPE_UINT64 ||
                                 t == TYPE_INT32  || t == TYPE_INT64;
    /* u32 -> u64, i64 */
    if (f == TYPE_UINT32) return t == TYPE_UINT64 || t == TYPE_INT64;

    /* f32 -> f64 */
    if (f == TYPE_FLOAT32) return t == TYPE_FLOAT64;

    return false;
}

Type *type_common_numeric(Type *a, Type *b) {
    if (a->kind == TYPE_ERROR) return b;
    if (b->kind == TYPE_ERROR) return a;
    if (type_eq(a, b)) return a;
    if (type_can_widen(a, b)) return b;
    if (type_can_widen(b, a)) return a;
    return NULL;
}

Type *type_enum_underlying(Type *t) {
    if (t && t->kind == TYPE_ENUM) return t->enu.repr ? t->enu.repr : type_int32();
    return t;
}

Type *type_from_int_suffix(const char *suffix, int len) {
    if (!suffix || len == 0) return type_int32();

    struct { const char *s; int l; Type *(*fn)(void); } map[] = {
        {"i8",  2, type_int8},   {"i16", 3, type_int16},
        {"i32", 3, type_int32},  {"i64", 3, type_int64},
        {"u8",  2, type_uint8},  {"u16", 3, type_uint16},
        {"u32", 3, type_uint32}, {"u64", 3, type_uint64},
        {"isize", 5, type_isize}, {"usize", 5, type_usize},
    };

    for (int i = 0; i < (int)(sizeof(map)/sizeof(map[0])); i++) {
        if (map[i].l == len && memcmp(suffix, map[i].s, (size_t)len) == 0) {
            return map[i].fn();
        }
    }
    return NULL;
}

Type *type_from_float_suffix(const char *suffix, int len) {
    if (len == 3 && memcmp(suffix, "f32", 3) == 0) return type_float32();
    if (len == 3 && memcmp(suffix, "f64", 3) == 0) return type_float64();
    return NULL;
}

/* The built-in type names and the types they denote. */
#define PRIM(s, fn) { s, (int)sizeof(s) - 1, fn }
static const struct { const char *n; int l; Type *(*fn)(void); } PRIMITIVE_TYPES[] = {
    PRIM("i8", type_int8),
    PRIM("i16", type_int16),
    PRIM("i32", type_int32),
    PRIM("i64", type_int64),
    PRIM("u8", type_uint8),
    PRIM("u16", type_uint16),
    PRIM("u32", type_uint32),
    PRIM("u64", type_uint64),
    PRIM("f32", type_float32),
    PRIM("f64", type_float64),
    PRIM("bool", type_bool),
    PRIM("char", type_char),
    PRIM("str", type_str),
    PRIM("cstr", type_cstr),
    PRIM("any", type_any_ptr),
    PRIM("isize", type_isize),
    PRIM("usize", type_usize),
};
#undef PRIM
#define PRIMITIVE_COUNT ((int)(sizeof PRIMITIVE_TYPES / sizeof PRIMITIVE_TYPES[0]))

int type_primitive_count(void) { return PRIMITIVE_COUNT; }

const char *type_primitive_name(int i) { return PRIMITIVE_TYPES[i].n; }

Type *type_from_name(const char *s, int len) {
    for (int i = 0; i < PRIMITIVE_COUNT; i++) {
        if (PRIMITIVE_TYPES[i].l == len && memcmp(s, PRIMITIVE_TYPES[i].n, (size_t)len) == 0)
            return PRIMITIVE_TYPES[i].fn();
    }
    return NULL;
}

Type *type_type_var(Arena *a, const char *name) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_TYPE_VAR;
    t->type_var.name = name;
    return t;
}

Type *type_const_int(Arena *a, int64_t value) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_CONST_INT;
    t->const_int.value = value;
    return t;
}

Type *type_const_expr(Arena *a, struct Expr *expr) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_CONST_EXPR;
    t->const_expr.expr = expr;
    return t;
}

Type *type_fixed_array_sym(Arena *a, Type *elem, Type *size_ref) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_FIXED_ARRAY;
    t->fixed_array.elem = elem;
    t->fixed_array.size = 0;
    t->fixed_array.size_ref = size_ref;
    return t;
}

bool type_is_const_arg(Type *t) {
    return t && (t->kind == TYPE_CONST_INT || t->kind == TYPE_CONST_EXPR);
}

bool type_fixed_array_size(Type *t, int64_t *out) {
    if (!t || t->kind != TYPE_FIXED_ARRAY) return false;
    if (!t->fixed_array.size_ref) { *out = t->fixed_array.size; return true; }
    if (t->fixed_array.size_ref->kind == TYPE_CONST_INT) {
        *out = t->fixed_array.size_ref->const_int.value;
        return true;
    }
    return false;
}

/* The rule on a length known at compile time, shared by every construct that
 * states one: a slice literal's length (its `len` or element count), a fixed
 * array's size, which must also be positive, and a string literal's byte
 * count. A length must be non-negative, and it must fit the stored length of
 * --len-repr, because every one of them is viewed as a slice. NULL when `n` is
 * valid, else the diagnostic (malloc'd), naming the length as `what`. */
char *static_length_error(const char *what, int64_t n, bool must_be_positive) {
    if (must_be_positive && n <= 0)
        return str_sprintf("%s must be positive, got %lld", what, (long long)n);
    if (n < 0)
        return str_sprintf("%s cannot be negative, got %lld", what, (long long)n);
    if (n > fc_len_max())
        return str_sprintf("%s %lld exceeds --len-repr %d length capacity %lld",
                           what, (long long)n, g_len_repr, (long long)fc_len_max());
    return NULL;
}

/* ---- Const-generic expression evaluation ----
 *
 * A TYPE_CONST_EXPR carries a pass2-normalized expression tree whose only
 * nodes are integer and bool literals, const-param references
 * (EXPR_TYPE_VAR_REF), binary arithmetic, bitwise, comparison and logical
 * operators, unary - ~ and !, and fixed-width integer casts (the node set
 * const_expr_node_ok admits; static_assert conditions use the boolean ones).
 * Evaluation is context-free, over int64_t with two's-complement wrap and
 * masked shifts (the semantics of pass2's try_eval_const), so it can run
 * inside type_substitute and monomorph's substitute_type_args, which have no
 * pass2 context. On failure the error is stashed in a single-slot last-error
 * (the compiler is single-threaded); the caller that owns a diagnostic site
 * reports it via const_eval_take_error. */
static const char *g_const_eval_err = NULL;
static SrcLoc g_const_eval_err_loc;

const char *const_eval_take_error(SrcLoc *loc) {
    const char *msg = g_const_eval_err;
    if (msg && loc) *loc = g_const_eval_err_loc;
    g_const_eval_err = NULL;
    return msg;
}

bool const_eval_error_pending(void) {
    return g_const_eval_err != NULL;
}

static void const_eval_fail(const Expr *e, const char *msg) {
    /* First failure wins: it names the innermost real cause. */
    if (!g_const_eval_err) {
        g_const_eval_err = msg;
        g_const_eval_err_loc = e ? e->loc : (SrcLoc){0};
    }
}

/* The value const parameter `name` is bound to under (var_names, concrete,
 * count). True with *out when it is bound to a value. False with no error when
 * it is unbound or bound to another symbolic parameter (a generic body naming
 * wide<'n> with the caller's own 'n): the expression stays symbolic. False
 * with an error stashed (at `at`, which may be NULL) when it is bound to a
 * type. */
static bool const_param_value(const char *name, const Expr *at, const char **var_names,
                              Type **concrete, int count, int64_t *out) {
    for (int i = 0; i < count; i++) {
        if (var_names[i] != name) continue;
        if (concrete[i]->kind == TYPE_CONST_INT) {
            *out = concrete[i]->const_int.value;
            return true;
        }
        if (concrete[i]->kind != TYPE_TYPE_VAR && concrete[i]->kind != TYPE_CONST_EXPR)
            const_eval_fail(at, "generic parameter used as a constant is bound to a type");
        return false;
    }
    return false;
}

uint64_t const_mask_extend(uint64_t v, int width, bool is_signed) {
    if (width >= 64) return v;
    uint64_t mask = ((uint64_t)1 << width) - 1;
    v &= mask;
    if (is_signed && (v & ((uint64_t)1 << (width - 1))))
        v |= ~mask;
    return v;
}

bool const_op_yields_bool(TokenKind op) {
    switch (op) {
    case TOK_EQEQ: case TOK_BANGEQ: case TOK_LT: case TOK_GT:
    case TOK_LTEQ: case TOK_GTEQ: case TOK_AMPAMP: case TOK_PIPEPIPE:
        return true;
    default:
        return false;
    }
}

ConstOpStatus const_unary_op(TokenKind op, uint64_t v, int width, bool is_signed,
                             uint64_t *out) {
    switch (op) {
    case TOK_MINUS: *out = const_mask_extend(0 - v, width, is_signed); return CONST_OP_OK;
    case TOK_TILDE: *out = const_mask_extend(~v, width, is_signed);    return CONST_OP_OK;
    case TOK_BANG:  *out = v == 0;                                      return CONST_OP_OK;
    default:        return CONST_OP_UNSUPPORTED;
    }
}

bool const_binary_op_supported(TokenKind op) {
    uint64_t r;
    return const_binary_op(op, 0, 1, 64, true, &r) != CONST_OP_UNSUPPORTED;
}

bool const_unary_op_supported(TokenKind op) {
    uint64_t r;
    return const_unary_op(op, 0, 64, true, &r) != CONST_OP_UNSUPPORTED;
}

bool const_cast_value(Type *target, uint64_t v, uint64_t *out) {
    int w = target ? type_fixed_int_bits(target) : 0;
    if (w == 0) return false;
    *out = const_mask_extend(v, w, type_is_signed(target));
    return true;
}

ConstOpStatus const_binary_op(TokenKind op, uint64_t l, uint64_t r, int width,
                              bool is_signed, uint64_t *out) {
    switch (op) {
    case TOK_EQEQ: case TOK_BANGEQ:
    case TOK_LT: case TOK_GT: case TOK_LTEQ: case TOK_GTEQ: {
        bool lt = is_signed ? (int64_t)l < (int64_t)r : l < r;
        bool gt = is_signed ? (int64_t)l > (int64_t)r : l > r;
        bool res = op == TOK_EQEQ ? l == r : op == TOK_BANGEQ ? l != r
                 : op == TOK_LT ? lt : op == TOK_GT ? gt
                 : op == TOK_LTEQ ? !gt : !lt;
        *out = res;
        return CONST_OP_OK;
    }
    case TOK_AMPAMP:   *out = l != 0 && r != 0; return CONST_OP_OK;
    case TOK_PIPEPIPE: *out = l != 0 || r != 0; return CONST_OP_OK;
    default: break;
    }
    uint64_t lv = const_mask_extend(l, width, is_signed);
    uint64_t rv = const_mask_extend(r, width, is_signed);
    uint64_t shamt = (uint64_t)(width - 1);
    uint64_t res;
    switch (op) {
    case TOK_PLUS:  res = lv + rv; break;
    case TOK_MINUS: res = lv - rv; break;
    case TOK_STAR:  res = lv * rv; break;
    case TOK_AMP:   res = lv & rv; break;
    case TOK_PIPE:  res = lv | rv; break;
    case TOK_CARET: res = lv ^ rv; break;
    case TOK_LTLT:  res = lv << (rv & shamt); break;
    case TOK_GTGT:
        res = is_signed ? (uint64_t)((int64_t)lv >> (rv & shamt)) : lv >> (rv & shamt);
        break;
    case TOK_SLASH:
    case TOK_PERCENT:
        if (rv == 0) return CONST_OP_DIV_ZERO;
        if (is_signed) {
            int64_t la = (int64_t)lv, ra = (int64_t)rv;
            if (ra == -1)   /* MIN / -1 wraps; computed without the C division, whose overflow is undefined */
                res = op == TOK_SLASH ? (uint64_t)0 - lv : 0;
            else
                res = op == TOK_SLASH ? (uint64_t)(la / ra) : (uint64_t)(la % ra);
        } else {
            res = op == TOK_SLASH ? lv / rv : lv % rv;
        }
        break;
    default:
        return CONST_OP_UNSUPPORTED;
    }
    *out = const_mask_extend(res, width, is_signed);
    return CONST_OP_OK;
}

/* The width and signedness `e` is evaluated at: in a typed evaluation its own
 * fixed-width integer type, else (and for a bool) the 64-bit signed domain of
 * const arguments and sizes. */
static void const_eval_width(const Expr *e, bool typed, int *width, bool *is_signed) {
    int w = typed && e->type ? type_fixed_int_bits(e->type) : 0;
    *width = w ? w : 64;
    *is_signed = w ? type_is_signed(e->type) : true;
}

/* Evaluate `e` with const params bound through (var_names, concrete, count),
 * where a binding for a const param is a TYPE_CONST_INT. `typed` evaluates
 * every node at its own type (const_eval_typed); otherwise the whole
 * expression is evaluated in the i64 domain. Returns false and stashes the
 * last-error on a hard failure; returns false without an error when a
 * referenced var is unbound (a still-symbolic template context, where the
 * caller keeps the expression symbolic). */
static bool const_expr_eval(Expr *e, bool typed, const char **var_names,
                            Type **concrete, int count, int64_t *out) {
    if (!e) return false;
    switch (e->kind) {
    case EXPR_INT_LIT:
        *out = (int64_t)e->int_lit.value;
        return true;
    case EXPR_BOOL_LIT:
        *out = e->bool_lit.value ? 1 : 0;
        return true;
    case EXPR_TYPE_VAR_REF: {
        int64_t v;
        if (!const_param_value(e->type_var_ref.name, e, var_names, concrete, count, &v))
            return false;
        int w; bool sg;
        const_eval_width(e, typed, &w, &sg);
        if ((int64_t)const_mask_extend((uint64_t)v, w, sg) != v) {
            const_eval_fail(e, "const parameter does not fit i32 in expression "
                "position (a const parameter is an i32 where it is read as a "
                "value; a value this large is usable only in a type or size "
                "position)");
            return false;
        }
        *out = v;
        return true;
    }
    case EXPR_UNARY_PREFIX: {
        int64_t v;
        if (!const_expr_eval(e->unary_prefix.operand, typed, var_names, concrete, count, &v))
            return false;
        int w; bool sg;
        const_eval_width(e, typed, &w, &sg);
        uint64_t res;
        if (const_unary_op(e->unary_prefix.op, (uint64_t)v, w, sg, &res) != CONST_OP_OK) {
            const_eval_fail(e, "operator not allowed in a const-generic expression");
            return false;
        }
        *out = (int64_t)res;
        return true;
    }
    case EXPR_BINARY: {
        int64_t l, r;
        if (!const_expr_eval(e->binary.left, typed, var_names, concrete, count, &l)) return false;
        if (!const_expr_eval(e->binary.right, typed, var_names, concrete, count, &r)) return false;
        /* A comparison is made at its operands' type; everything else at its
         * own. */
        int w; bool sg;
        const_eval_width(const_op_yields_bool(e->binary.op) ? e->binary.left : e,
                         typed, &w, &sg);
        uint64_t res;
        switch (const_binary_op(e->binary.op, (uint64_t)l, (uint64_t)r, w, sg, &res)) {
        case CONST_OP_OK:
            *out = (int64_t)res;
            return true;
        case CONST_OP_DIV_ZERO:
            const_eval_fail(e, e->binary.op == TOK_SLASH
                ? "division by zero in const-generic expression"
                : "modulo by zero in const-generic expression");
            return false;
        case CONST_OP_UNSUPPORTED:
            break;
        }
        const_eval_fail(e, "operator not allowed in a const-generic expression");
        return false;
    }
    case EXPR_CAST: {
        int64_t v;
        if (!const_expr_eval(e->cast.operand, typed, var_names, concrete, count, &v)) return false;
        uint64_t res;
        if (!const_cast_value(e->cast.target, (uint64_t)v, &res)) {
            const_eval_fail(e, "cast in a const-generic expression must target a fixed-width integer type");
            return false;
        }
        *out = (int64_t)res;
        return true;
    }
    default:
        const_eval_fail(e, "expression not allowed in a const-generic argument");
        return false;
    }
}

bool slice_literal_len(const Expr *lit, const char **var_names, Type **concrete,
                       int count, int64_t *out) {
    Expr *n = lit->array_lit.size_expr;
    if (n->kind == EXPR_INT_LIT) {
        *out = (int64_t)n->int_lit.value;
        return true;
    }
    Type size = { .kind = TYPE_CONST_EXPR };
    size.const_expr.expr = n;
    return const_type_eval(&size, var_names, concrete, count, out);
}

bool const_eval_typed(Expr *e, const char **var_names, Type **concrete,
                      int count, int64_t *out) {
    return const_expr_eval(e, true, var_names, concrete, count, out);
}

/* Public entry: evaluate a const-arg carrier type (TYPE_CONST_INT or
 * TYPE_CONST_EXPR, or a TYPE_TYPE_VAR const param) under the given bindings.
 * Same failure contract as const_expr_eval. */
bool const_type_eval(Type *t, const char **var_names, Type **concrete,
                     int count, int64_t *out) {
    if (!t) return false;
    if (t->kind == TYPE_CONST_INT) { *out = t->const_int.value; return true; }
    if (t->kind == TYPE_TYPE_VAR)
        return const_param_value(t->type_var.name, NULL, var_names, concrete, count, out);
    if (t->kind == TYPE_CONST_EXPR)
        return const_expr_eval(t->const_expr.expr, false, var_names, concrete, count, out);
    return false;
}

Type *type_byval_aggregate(Type *t) {
    if (!t) return NULL;
    switch (t->kind) {
    case TYPE_STUB:
    case TYPE_STRUCT:
    case TYPE_UNION:       return t;
    case TYPE_FIXED_ARRAY: return type_byval_aggregate(t->fixed_array.elem);
    /* An option's value-first struct embeds its inner; a null-sentinel
     * option's inner is a pointer, which ends the walk. */
    case TYPE_OPTION:      return type_byval_aggregate(t->option.inner);
    case TYPE_RESULT:      return type_byval_aggregate(t->result.inner);
    CASE_TYPE_PRIMITIVES:
    case TYPE_POINTER:
    case TYPE_SLICE:
    case TYPE_FUNC: case TYPE_C_FUNC:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return NULL;
}

bool option_inner_is_null_sentinel(const Type *inner) {
    return inner && (inner->kind == TYPE_POINTER || inner->kind == TYPE_ANY_PTR ||
                     inner->kind == TYPE_C_FUNC);
}

bool type_needs_eq_func(Type *t) {
    if (!t) return false;
    switch (t->kind) {
    case TYPE_STRUCT:
        /* A bit-layout struct is an integer: C's == */
        return t->struc.bits_repr == NULL;
    case TYPE_UNION:
    case TYPE_SLICE:
    case TYPE_FUNC:
    case TYPE_FIXED_ARRAY:
        return true;
    case TYPE_OPTION:
        /* A null-sentinel option is a pointer: C's == (NULL for none) */
        return !option_inner_is_null_sentinel(t->option.inner);
    case TYPE_RESULT:
        /* Always the { err; value } struct; no sentinel specialization */
        return true;
    case TYPE_STUB:
        return false;  /* unresolved stubs don't need eq functions */
    CASE_TYPE_PRIMITIVES:
    case TYPE_POINTER:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_C_FUNC:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return false;
}

bool type_needs_cmp_func(Type *t) {
    return type_needs_eq_func(t) || type_is_bits_struct(t);
}

/* A fully substituted generic struct/union instance shares one subtree between
 * a field type and the matching type argument (type_substitute returns the
 * same node for both). So a chain like wrap<wrap<...<i32>>> is a linear-size
 * DAG, but a naive walk through both a struct's fields and its type_args
 * visits each shared node twice per level: O(2^depth). A divergent generic
 * (e.g. f(wrap{v=x}) instantiating f<wrap<'a>> -> f<wrap<wrap<'a>>> -> ...)
 * builds such chains. A set of struct/union/stub nodes already proven free of
 * type vars visits each node once (the set itself is a linear scan, so a
 * lookup costs its size, which stays small): a `true` result returns all the way out,
 * so only the clean (false) results need memoizing. The set holds only the
 * branching nodes (struct/union/stub); single-child constructors
 * (pointer/option/slice/array) cannot compound a revisit. */
typedef struct {
    Type **items;
    int count, cap;
    Type *inline_buf[64];   /* avoids any heap allocation for ordinary types */
} TypeVarCleanSet;

static bool clean_set_has(TypeVarCleanSet *s, Type *t) {
    for (int i = 0; i < s->count; i++)
        if (s->items[i] == t) return true;
    return false;
}

static void clean_set_add(TypeVarCleanSet *s, Type *t) {
    if (s->count == s->cap) {
        int ncap = s->cap * 2;
        Type **ni;
        if (s->items == s->inline_buf) {
            ni = xmalloc(sizeof(Type*) * (size_t)ncap);
            memcpy(ni, s->items, sizeof(Type*) * (size_t)s->count);
        } else {
            ni = xrealloc(s->items, sizeof(Type*) * (size_t)ncap);
        }
        s->items = ni;
        s->cap = ncap;
    }
    s->items[s->count++] = t;
}

static bool type_contains_type_var_memo(Type *t, TypeVarCleanSet *clean) {
    diag_stack_check_here();
    if (!t) return false;
    switch (t->kind) {
    case TYPE_TYPE_VAR: return true;
    case TYPE_POINTER:  return type_contains_type_var_memo(t->pointer.pointee, clean);
    case TYPE_SLICE:    return type_contains_type_var_memo(t->slice.elem, clean);
    case TYPE_OPTION:   return type_contains_type_var_memo(t->option.inner, clean);
    case TYPE_RESULT:   return type_contains_type_var_memo(t->result.inner, clean);
    case TYPE_FIXED_ARRAY:
        if (t->fixed_array.size_ref &&
            type_contains_type_var_memo(t->fixed_array.size_ref, clean)) return true;
        return type_contains_type_var_memo(t->fixed_array.elem, clean);
    case TYPE_CONST_INT:  return false;
    case TYPE_CONST_EXPR: return true;   /* exists only while symbolic; never memo-clean */
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            if (type_contains_type_var_memo(t->func.param_types[i], clean)) return true;
        return type_contains_type_var_memo(t->func.return_type, clean);
    case TYPE_STRUCT:
        if (clean_set_has(clean, t)) return false;
        for (int i = 0; i < t->struc.field_count; i++)
            if (type_contains_type_var_memo(t->struc.fields[i].type, clean)) return true;
        for (int i = 0; i < t->struc.type_arg_count; i++)
            if (type_contains_type_var_memo(t->struc.type_args[i], clean)) return true;
        clean_set_add(clean, t);
        return false;
    case TYPE_UNION:
        if (clean_set_has(clean, t)) return false;
        for (int i = 0; i < t->unio.variant_count; i++)
            if (type_contains_type_var_memo(t->unio.variants[i].payload, clean)) return true;
        for (int i = 0; i < t->unio.type_arg_count; i++)
            if (type_contains_type_var_memo(t->unio.type_args[i], clean)) return true;
        clean_set_add(clean, t);
        return false;
    case TYPE_STUB:
        if (clean_set_has(clean, t)) return false;
        for (int i = 0; i < t->stub.type_arg_count; i++)
            if (type_contains_type_var_memo(t->stub.type_args[i], clean)) return true;
        clean_set_add(clean, t);
        return false;
    CASE_TYPE_PRIMITIVES:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return false;
}

bool type_contains_type_var(Type *t) {
    TypeVarCleanSet clean;
    clean.items = clean.inline_buf;
    clean.count = 0;
    clean.cap = (int)(sizeof(clean.inline_buf) / sizeof(clean.inline_buf[0]));
    bool r = type_contains_type_var_memo(t, &clean);
    if (clean.items != clean.inline_buf) free(clean.items);
    return r;
}

typedef struct {
    TypeVarVisitFn visit;
    TypeArgKindFn arg_kind;
    void *ctx;
} VarWalk;

static void const_expr_walk_vars_child(Expr *e, void *w);

static void const_expr_walk_vars(VarWalk *w, Expr *e) {
    if (!e) return;
    if (e->kind == EXPR_TYPE_VAR_REF) {
        w->visit(e->type_var_ref.name, GP_CONST, w->ctx);
        return;
    }
    expr_for_each_child(e, const_expr_walk_vars_child, w);
}

static void const_expr_walk_vars_child(Expr *e, void *w) {
    const_expr_walk_vars(w, e);
}

static uint8_t arg_slot_kind(VarWalk *w, Type *named, int i) {
    return w->arg_kind ? w->arg_kind(named, i, w->ctx) : GP_UNKNOWN;
}

static void walk_vars(VarWalk *w, Type *t, uint8_t pos_kind) {
    diag_stack_check_here();
    if (!t) return;
    switch (t->kind) {
    case TYPE_TYPE_VAR: w->visit(t->type_var.name, pos_kind, w->ctx); return;
    case TYPE_POINTER: walk_vars(w, t->pointer.pointee, GP_TYPE); return;
    case TYPE_SLICE:   walk_vars(w, t->slice.elem, GP_TYPE); return;
    case TYPE_OPTION:  walk_vars(w, t->option.inner, GP_TYPE); return;
    case TYPE_RESULT:  walk_vars(w, t->result.inner, GP_TYPE); return;
    case TYPE_FIXED_ARRAY:
        walk_vars(w, t->fixed_array.elem, GP_TYPE);
        walk_vars(w, t->fixed_array.size_ref, GP_CONST);
        return;
    case TYPE_CONST_EXPR: const_expr_walk_vars(w, t->const_expr.expr); return;
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            walk_vars(w, t->func.param_types[i], GP_TYPE);
        walk_vars(w, t->func.return_type, GP_TYPE);
        return;
    case TYPE_STRUCT:
        for (int i = 0; i < t->struc.field_count; i++)
            walk_vars(w, t->struc.fields[i].type, GP_TYPE);
        for (int i = 0; i < t->struc.type_arg_count; i++)
            walk_vars(w, t->struc.type_args[i], arg_slot_kind(w, t, i));
        return;
    case TYPE_UNION:
        for (int i = 0; i < t->unio.variant_count; i++)
            walk_vars(w, t->unio.variants[i].payload, GP_TYPE);
        for (int i = 0; i < t->unio.type_arg_count; i++)
            walk_vars(w, t->unio.type_args[i], arg_slot_kind(w, t, i));
        return;
    case TYPE_STUB:
        for (int i = 0; i < t->stub.type_arg_count; i++)
            walk_vars(w, t->stub.type_args[i], arg_slot_kind(w, t, i));
        return;
    CASE_TYPE_PRIMITIVES:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_CONST_INT:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        return;
    }
}

void type_walk_vars(Type *t, TypeVarVisitFn visit, TypeArgKindFn arg_kind, void *ctx) {
    VarWalk w = { visit, arg_kind, ctx };
    walk_vars(&w, t, GP_TYPE);
}

typedef struct {
    const char ***vars;
    uint8_t **kinds;            /* NULL: names only */
    int *count;
    int *cap;
    const char **conflict_var;
} VarList;

/* Add a variable once. With kinds, the first definite kind sticks and a
 * different definite kind later records the first conflicting variable. */
static void var_list_add(const char *name, uint8_t kind, void *ctx) {
    VarList *l = ctx;
    for (int i = 0; i < *l->count; i++) {
        if ((*l->vars)[i] != name) continue;
        if (!l->kinds) return;
        uint8_t *k = &(*l->kinds)[i];
        if (*k == GP_UNKNOWN) *k = kind;
        else if (kind != GP_UNKNOWN && kind != *k && !*l->conflict_var)
            *l->conflict_var = name;
        return;
    }
    if (*l->count >= *l->cap) {
        *l->cap = *l->cap ? *l->cap * 2 : 8;
        *l->vars = xrealloc(*l->vars, (size_t)*l->cap * sizeof(**l->vars));
        if (l->kinds) *l->kinds = xrealloc(*l->kinds, (size_t)*l->cap * sizeof(**l->kinds));
    }
    (*l->vars)[*l->count] = name;
    if (l->kinds) (*l->kinds)[*l->count] = kind;
    (*l->count)++;
}

void type_collect_vars(Type *t, const char ***vars, int *count, int *cap) {
    VarList l = { vars, NULL, count, cap, NULL };
    type_walk_vars(t, var_list_add, NULL, &l);
}

void type_collect_vars_kinds(Type *t, const char ***vars, uint8_t **kinds,
                             int *count, int *cap, const char **conflict_var) {
    VarList l = { vars, kinds, count, cap, conflict_var };
    type_walk_vars(t, var_list_add, NULL, &l);
}

/* Partially substitute a const-generic expression: bound const params become
 * integer literal nodes, unbound ones stay symbolic. Returns the original
 * node when nothing changed. */
static Expr *const_expr_subst(Arena *a, Expr *e, const char **var_names,
                              Type **concrete, int count) {
    diag_stack_check_here();
    if (!e) return NULL;
    switch (e->kind) {
    case EXPR_TYPE_VAR_REF: {
        for (int i = 0; i < count; i++) {
            if (var_names[i] != e->type_var_ref.name) continue;
            if (concrete[i]->kind == TYPE_CONST_INT) {
                Expr *lit = arena_alloc(a, sizeof(Expr));
                lit->kind = EXPR_INT_LIT;
                lit->loc = e->loc;
                lit->int_lit.value = (uint64_t)concrete[i]->const_int.value;
                lit->int_lit.negative = concrete[i]->const_int.value < 0;
                return lit;
            }
            if (concrete[i]->kind == TYPE_TYPE_VAR &&
                concrete[i]->type_var.name != e->type_var_ref.name) {
                /* Renamed to the instantiating context's own const param. */
                Expr *ref = arena_alloc(a, sizeof(Expr));
                *ref = *e;
                ref->type_var_ref.name = concrete[i]->type_var.name;
                return ref;
            }
            if (concrete[i]->kind == TYPE_CONST_EXPR)
                return concrete[i]->const_expr.expr;  /* splice the caller's expression */
            return e;  /* same name, or a kind error the gate/eval catches */
        }
        return e;
    }
    case EXPR_UNARY_PREFIX: {
        Expr *op = const_expr_subst(a, e->unary_prefix.operand, var_names, concrete, count);
        if (op == e->unary_prefix.operand) return e;
        Expr *n = arena_alloc(a, sizeof(Expr));
        *n = *e;
        n->unary_prefix.operand = op;
        return n;
    }
    case EXPR_BINARY: {
        Expr *l = const_expr_subst(a, e->binary.left, var_names, concrete, count);
        Expr *r = const_expr_subst(a, e->binary.right, var_names, concrete, count);
        if (l == e->binary.left && r == e->binary.right) return e;
        Expr *n = arena_alloc(a, sizeof(Expr));
        *n = *e;
        n->binary.left = l;
        n->binary.right = r;
        return n;
    }
    case EXPR_CAST: {
        Expr *op = const_expr_subst(a, e->cast.operand, var_names, concrete, count);
        if (op == e->cast.operand) return e;
        Expr *n = arena_alloc(a, sizeof(Expr));
        *n = *e;
        n->cast.operand = op;
        return n;
    }
    default: return e;
    }
}

Type *type_substitute(Arena *a, Type *t, const char **var_names, Type **concrete, int count) {
    diag_stack_check_here();
    if (!t) return NULL;
    switch (t->kind) {
    case TYPE_TYPE_VAR:
        for (int i = 0; i < count; i++)
            if (var_names[i] == t->type_var.name)
                return concrete[i];
        return t; /* unbound type var: leave as is */
    case TYPE_CONST_INT:
        return t;
    case TYPE_CONST_EXPR: {
        int64_t v;
        const char *pre_err = g_const_eval_err;
        if (const_type_eval(t, var_names, concrete, count, &v))
            return type_const_int(a, v);
        if (g_const_eval_err != pre_err) return type_error();  /* caller reports via const_eval_take_error */
        Expr *ne = const_expr_subst(a, t->const_expr.expr, var_names, concrete, count);
        if (ne == t->const_expr.expr) return t;
        return type_const_expr(a, ne);
    }
    case TYPE_POINTER: {
        Type *inner = type_substitute(a, t->pointer.pointee, var_names, concrete, count);
        if (inner == t->pointer.pointee) return t;
        Type *result = type_pointer(a, inner);
        if (t->is_const) result = type_make_const(a, result);
        return result;
    }
    case TYPE_SLICE: {
        Type *inner = type_substitute(a, t->slice.elem, var_names, concrete, count);
        if (inner == t->slice.elem) return t;
        Type *result = type_slice(a, inner);
        if (t->is_const) result = type_make_const(a, result);
        return result;
    }
    case TYPE_OPTION: {
        Type *inner = type_substitute(a, t->option.inner, var_names, concrete, count);
        if (inner == t->option.inner) return t;
        return type_option(a, inner);
    }
    case TYPE_RESULT: {
        Type *inner = type_substitute(a, t->result.inner, var_names, concrete, count);
        if (inner == t->result.inner) return t;
        return type_result(a, inner);
    }
    case TYPE_FIXED_ARRAY: {
        Type *inner = type_substitute(a, t->fixed_array.elem, var_names, concrete, count);
        if (!t->fixed_array.size_ref) {
            if (inner == t->fixed_array.elem) return t;
            return type_fixed_array(a, inner, t->fixed_array.size);
        }
        /* Symbolic size: fold to concrete when the bindings resolve it. */
        int64_t v;
        const char *pre_err = g_const_eval_err;
        if (const_type_eval(t->fixed_array.size_ref, var_names, concrete, count, &v))
            return type_fixed_array(a, inner, v);
        if (g_const_eval_err != pre_err) return type_error();  /* hard failure; caller reports via const_eval_take_error */
        Type *nref = type_substitute(a, t->fixed_array.size_ref, var_names, concrete, count);
        if (type_is_error(nref)) return type_error();
        if (inner == t->fixed_array.elem && nref == t->fixed_array.size_ref) return t;
        return type_fixed_array_sym(a, inner, nref);
    }
    case TYPE_FUNC: case TYPE_C_FUNC: {
        bool changed = false;
        Type **params = arena_alloc(a, sizeof(Type*) * (size_t)t->func.param_count);
        for (int i = 0; i < t->func.param_count; i++) {
            params[i] = type_substitute(a, t->func.param_types[i], var_names, concrete, count);
            if (params[i] != t->func.param_types[i]) changed = true;
        }
        Type *ret = type_substitute(a, t->func.return_type, var_names, concrete, count);
        if (ret != t->func.return_type) changed = true;
        if (!changed) return t;
        Type *nf = arena_alloc(a, sizeof(Type));
        nf->kind = t->kind;
        nf->func.param_types = params;
        nf->func.param_count = t->func.param_count;
        nf->func.return_type = ret;
        nf->func.is_variadic = t->func.is_variadic;
        nf->func.is_seq = t->func.is_seq;
        nf->func.type_params = t->func.type_params;
        nf->func.type_param_count = t->func.type_param_count;
        return nf;
    }
    case TYPE_STRUCT: {
        bool changed = false;
        StructField *fields = arena_alloc(a, sizeof(StructField) * (size_t)t->struc.field_count);
        for (int i = 0; i < t->struc.field_count; i++) {
            fields[i] = t->struc.fields[i];
            fields[i].type = type_substitute(a, t->struc.fields[i].type, var_names, concrete, count);
            if (fields[i].type != t->struc.fields[i].type) changed = true;
        }
        /* Also substitute type_args if present */
        Type **new_targs = NULL;
        int new_targ_count = t->struc.type_arg_count;
        if (new_targ_count > 0) {
            new_targs = arena_alloc(a, sizeof(Type*) * (size_t)new_targ_count);
            for (int i = 0; i < new_targ_count; i++) {
                new_targs[i] = type_substitute(a, t->struc.type_args[i], var_names, concrete, count);
                if (new_targs[i] != t->struc.type_args[i]) changed = true;
            }
        }
        if (!changed) return t;
        Type *ns = arena_alloc(a, sizeof(Type));
        ns->kind = TYPE_STRUCT;
        ns->struc.name = t->struc.name;
        ns->struc.qualified_name = t->struc.qualified_name;
        ns->struc.c_name = t->struc.c_name;
        ns->struc.is_c_union = t->struc.is_c_union;
        ns->struc.is_tuple = t->struc.is_tuple;
        ns->struc.is_packed = t->struc.is_packed;
        ns->struc.bits_repr = t->struc.bits_repr;
        ns->struc.fields = fields;
        ns->struc.field_count = t->struc.field_count;
        ns->struc.type_args = new_targs;
        ns->struc.type_arg_count = new_targ_count;
        ns->struc.resolved_sym = t->struc.resolved_sym;
        /* For a substituted tuple, the canonical name is re-derived later by
         * mono_resolve_type_names or pass2's register_concrete_tuple (which
         * hold the intern table). type_eq compares tuples structurally in the
         * meantime. */
        return ns;
    }
    case TYPE_UNION: {
        bool changed = false;
        UnionVariant *vars = arena_alloc(a, sizeof(UnionVariant) * (size_t)t->unio.variant_count);
        for (int i = 0; i < t->unio.variant_count; i++) {
            vars[i] = t->unio.variants[i];
            vars[i].payload = type_substitute(a, t->unio.variants[i].payload, var_names, concrete, count);
            if (vars[i].payload != t->unio.variants[i].payload) changed = true;
        }
        /* Also substitute type_args if present */
        Type **new_targs = NULL;
        int new_targ_count = t->unio.type_arg_count;
        if (new_targ_count > 0) {
            new_targs = arena_alloc(a, sizeof(Type*) * (size_t)new_targ_count);
            for (int i = 0; i < new_targ_count; i++) {
                new_targs[i] = type_substitute(a, t->unio.type_args[i], var_names, concrete, count);
                if (new_targs[i] != t->unio.type_args[i]) changed = true;
            }
        }
        if (!changed) return t;
        Type *nu = arena_alloc(a, sizeof(Type));
        nu->kind = TYPE_UNION;
        nu->unio.name = t->unio.name;
        nu->unio.qualified_name = t->unio.qualified_name;
        nu->unio.variants = vars;
        nu->unio.variant_count = t->unio.variant_count;
        nu->unio.type_args = new_targs;
        nu->unio.type_arg_count = new_targ_count;
        nu->unio.resolved_sym = t->unio.resolved_sym;
        return nu;
    }
    case TYPE_STUB: {
        bool changed = false;
        Type **new_targs = NULL;
        int new_targ_count = t->stub.type_arg_count;
        if (new_targ_count > 0) {
            new_targs = arena_alloc(a, sizeof(Type*) * (size_t)new_targ_count);
            for (int i = 0; i < new_targ_count; i++) {
                new_targs[i] = type_substitute(a, t->stub.type_args[i], var_names, concrete, count);
                if (new_targs[i] != t->stub.type_args[i]) changed = true;
            }
        }
        if (!changed) return t;
        Type *ns = arena_alloc(a, sizeof(Type));
        ns->kind = TYPE_STUB;
        ns->stub.name = t->stub.name;
        ns->stub.qualified_name = t->stub.qualified_name;
        ns->stub.type_args = new_targs;
        ns->stub.type_arg_count = new_targ_count;
        ns->stub.base_name = t->stub.base_name;
        return ns;
    }
    CASE_TYPE_PRIMITIVES:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return t;
}

/* Append a length-prefixed, self-delimiting encoding of `piece` ("3_i32")
 * onto `acc`. `piece` is consumed (freed). The leading decimal length keeps a
 * join of components injective even when components themselves contain '_'
 * separators: the boundary between components is always implied by the length,
 * never inferred from a '_'. */
static char *mangle_append_piece(char *acc, char *piece) {
    acc = str_appendf(acc, "%zu_%s", strlen(piece), piece);
    free(piece);
    return acc;
}

/* base "__" lp(arg)*, or the bare base when there are no args. */
static char *mangle_with_args(const char *base, Type **args, int count) {
    char *r = str_dup(base);
    if (count > 0) {
        r = str_appendf(r, "__");
        for (int i = 0; i < count; i++)
            r = mangle_append_piece(r, mangle_type_name(args[i]));
    }
    return r;
}

/* "fc_tupleN" "__" lp(field type)*: a tuple's identity is its element list,
 * joined the same way as generic arguments. */
static char *mangle_tuple(StructField *fields, int n) {
    char *r = str_sprintf("fc_tuple%d", n);
    if (n > 0) {
        r = str_appendf(r, "__");
        for (int i = 0; i < n; i++)
            r = mangle_append_piece(r, mangle_type_name(fields[i].type));
    }
    return r;
}

/* A structural tag followed by the mangling of the type it wraps. */
static char *mangle_tagged(const char *tag, Type *inner) {
    char *in = mangle_type_name(inner);
    char *r = str_sprintf("%s%s", tag, in);
    free(in);
    return r;
}

/* Returns a type name suitable for mangling. The result is always a malloc'd
 * string that the caller must free (even for primitive types).
 *
 * The mangling is injective: distinct types produce distinct strings, so two
 * unrelated generic instantiations cannot share one C symbol. Two devices make
 * it so:
 *   - Every structural type constructor (pointer/slice/option/result/const/
 *     array/function/any*) is tagged with a leading "__" sequence. No leaf
 *     (struct/union/enum/primitive) name begins with "__": a user-written
 *     identifier cannot contain "__" (the lexer reserves it), and a mangled
 *     declaration name begins with "fc__". So a structural tag can be neither
 *     forged by nor confused with a leaf name: `i32*` mangles to "__pi32",
 *     which no struct name can spell.
 *   - Multi-component manglings (function params, plus the generic/tuple joins
 *     below) length-prefix each component, so a '_' inside one component is
 *     never mistaken for a component boundary. */
const char *instance_base_name(Type *t) {
    Symbol *sym;
    switch (t->kind) {
    case TYPE_STRUCT:
        sym = t->struc.resolved_sym;
        return sym && sym->type && sym->type->kind == TYPE_STRUCT && sym->type->struc.name
            ? sym->type->struc.name : t->struc.name;
    case TYPE_UNION:
        sym = t->unio.resolved_sym;
        return sym && sym->type && sym->type->kind == TYPE_UNION && sym->type->unio.name
            ? sym->type->unio.name : t->unio.name;
    case TYPE_STUB:
        return t->stub.base_name ? t->stub.base_name : t->stub.name;
    default:
        return NULL;
    }
}

char *mangle_type_name(Type *t) {
    diag_stack_check_here();
    if (!t) return str_dup("void");
    /* Const types get a "__c" structural tag. Only pointer/slice/any* carry a
     * const qualifier, so the inner mangling always begins with its own "__"
     * tag (or "str"/"cstr"), keeping the result unambiguous. */
    if (t->is_const) {
        Type tmp = *t;
        tmp.is_const = false;
        return mangle_tagged("__c", &tmp);
    }
    if (is_str_type(t)) return str_dup("str");
    if (is_cstr_type(t)) return str_dup("cstr");
    switch (t->kind) {
    case TYPE_INT8:    return str_dup("i8");
    case TYPE_INT16:   return str_dup("i16");
    case TYPE_INT32:   return str_dup("i32");
    case TYPE_INT64:   return str_dup("i64");
    case TYPE_UINT8:   return str_dup("u8");
    case TYPE_UINT16:  return str_dup("u16");
    case TYPE_UINT32:  return str_dup("u32");
    case TYPE_UINT64:  return str_dup("u64");
    case TYPE_ISIZE:   return str_dup("isize");
    case TYPE_USIZE:   return str_dup("usize");
    case TYPE_FLOAT32: return str_dup("f32");
    case TYPE_FLOAT64: return str_dup("f64");
    case TYPE_BOOL:    return str_dup("bool");
    case TYPE_VOID:    return str_dup("void");
    case TYPE_NEVER:   return str_dup("never"); /* defensive: never monomorphized */
    case TYPE_STRUCT:
        /* Spelled from the fields, so it never depends on whether a stored
         * tuple name was canonicalized yet. */
        if (t->struc.is_tuple)
            return mangle_tuple(t->struc.fields, t->struc.field_count);
        /* A generic instance spells base "__" lp(arg)* from structure (the
         * same recursion as the TYPE_STUB arm below), so the name is a pure
         * function of the type, not of which walk renamed the node first.
         * The base comes from the defining symbol (the canonical template
         * name set by pass1) when available, which makes the spelling
         * idempotent: re-mangling a node already renamed in place to its
         * instance name cannot double-mangle. */
        if (t->struc.type_arg_count > 0)
            return mangle_with_args(instance_base_name(t), t->struc.type_args,
                                    t->struc.type_arg_count);
        return str_dup(t->struc.name);
    case TYPE_UNION:
        /* Same structural spelling as the TYPE_STRUCT arm above. */
        if (t->unio.type_arg_count > 0)
            return mangle_with_args(instance_base_name(t), t->unio.type_args,
                                    t->unio.type_arg_count);
        return str_dup(t->unio.name);
    case TYPE_ENUM:    return str_dup(t->enu.name);
    case TYPE_STUB:
        /* A generic-instance stub (box<i32>) mangles like its monomorphized
         * struct (box__3_i32): base "__" lp(arg)*, through the same
         * mangle_with_args as mangle_generic_name. The args matter for a stub
         * nested in another instance's type args (box<box<i32>>, where the
         * inner arg is still an unresolved stub): mangled as the bare base
         * name, distinct instantiations would collide and resolve the wrong C
         * type name. A stub already renamed in place to its instance name
         * spells from its recorded base, so re-mangling it is idempotent. */
        return mangle_with_args(instance_base_name(t), t->stub.type_args,
                                t->stub.type_arg_count);
    case TYPE_TYPE_VAR: return str_dup(t->type_var.name);
    case TYPE_ANY_PTR: return str_dup("__y");
    case TYPE_ERROR:   return str_dup("__err"); /* defensive: never monomorphized */
    case TYPE_POINTER: return mangle_tagged("__p", t->pointer.pointee);
    case TYPE_SLICE:   return mangle_tagged("__l", t->slice.elem);
    case TYPE_OPTION:  return mangle_tagged("__o", t->option.inner);
    case TYPE_RESULT:  return mangle_tagged("__r", t->result.inner);
    case TYPE_FIXED_ARRAY: {
        /* A symbolic size only exists in template types, which are never
         * emitted; mangle the size_ref's display form defensively. */
        char *inner = mangle_type_name(t->fixed_array.elem);
        char *r = t->fixed_array.size_ref
            ? str_sprintf("__as%s_%s", type_name(t->fixed_array.size_ref), inner)
            : str_sprintf("__a%lld_%s", (long long)t->fixed_array.size, inner);
        free(inner);
        return r;
    }
    case TYPE_CONST_INT:
        /* "__k<value>" (or "__kn<abs>" for negatives, since '-' is not a C
         * identifier char). Injective alongside "__a...": the tag letter
         * differs, and the value is all digits. */
        if (t->const_int.value < 0)
            return str_sprintf("__kn%llu",
                               (unsigned long long)(0 - (uint64_t)t->const_int.value));
        return str_sprintf("__k%lld", (long long)t->const_int.value);
    case TYPE_CONST_EXPR:
        return str_dup("__unk");   /* defensive: never registered/emitted symbolic */
    case TYPE_FUNC:
    case TYPE_C_FUNC: {
        /* "__f" ("__h" for a C function pointer) <nparams> "_"
         * lp(param)* lp(ret) [ "_v" if variadic ] [ "_y" if it yields ]. The
         * param count tells the join where the params end and the return type
         * begins; each param/return is length-prefixed (mangle_append_piece). */
        char *r = str_sprintf(t->kind == TYPE_C_FUNC ? "__h%d_" : "__f%d_",
                              t->func.param_count);
        for (int i = 0; i < t->func.param_count; i++)
            r = mangle_append_piece(r, mangle_type_name(t->func.param_types[i]));
        r = mangle_append_piece(r, mangle_type_name(t->func.return_type));
        if (t->func.is_variadic) r = str_appendf(r, "_v");
        if (t->func.is_seq) r = str_appendf(r, "_y");
        return r;
    }
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return str_dup("__unk"); /* defensive: TYPE_COUNT etc. */
}

const char *mangle_generic_name(InternTable *intern_tbl, const char *base,
                                Type **type_args, int count) {
    /* base "__" lp(arg)*, which is injective. The "__" boundary is
     * unambiguous: every arg piece begins with its decimal length (a digit),
     * whereas any "__" inside a module-mangled base is followed by a name
     * segment (a letter or '_', never a digit). Length-prefixing each arg then
     * keeps the join itself injective. So neither `pair<foo_bar,baz>` vs
     * `pair<foo,bar_baz>` nor a base whose own name embeds "__<arg-like>" can
     * collide. */
    char *buf = mangle_with_args(base, type_args, count);
    const char *result = intern_cstr(intern_tbl, buf);
    free(buf);
    return result;
}

const char *tuple_canonical_name(InternTable *intern_tbl, StructField *fields, int n) {
    char *buf = mangle_tuple(fields, n);
    const char *result = intern_cstr(intern_tbl, buf);
    free(buf);
    return result;
}

Type *type_tuple(Arena *a, Type **elems, int n) {
    Type *t = arena_alloc(a, sizeof(Type));
    t->kind = TYPE_STRUCT;
    t->struc.is_tuple = true;
    t->struc.fields = arena_alloc(a, sizeof(StructField) * (size_t)(n > 0 ? n : 1));
    t->struc.field_count = n;
    for (int i = 0; i < n; i++) {
        char nm[16];
        int len = snprintf(nm, sizeof(nm), "e%d", i);
        char *fn = arena_alloc(a, (size_t)len + 1);
        memcpy(fn, nm, (size_t)len + 1);
        t->struc.fields[i].name = fn;
        t->struc.fields[i].type = elems[i];
    }
    return t;
}

char *type_inst_display(const char *name, Type **args, int count) {
    char *s = str_sprintf("%s", name ? mangled_source_name(name) : "?");
    if (count > 0) {
        s = str_appendf(s, "<");
        for (int i = 0; i < count; i++)
            s = str_appendf(s, "%s%s", i ? ", " : "",
                            args && args[i] ? type_name(args[i]) : "?");
        s = str_appendf(s, ">");
    }
    return s;
}

static bool is_void(const Type *t) {
    return t && t->kind == TYPE_VOID;
}

static char *void_misuse(const char *part, Type *t) {
    return str_sprintf("%s of '%s' is void, which is not a value type", part, type_name(t));
}

char *type_void_misuse(Type *t) {
    switch (t->kind) {
    case TYPE_POINTER:     return is_void(t->pointer.pointee) ? void_misuse("the target", t) : NULL;
    case TYPE_SLICE:       return is_void(t->slice.elem) ? void_misuse("the element type", t) : NULL;
    case TYPE_FIXED_ARRAY: return is_void(t->fixed_array.elem) ? void_misuse("the element type", t) : NULL;
    case TYPE_OPTION:      return is_void(t->option.inner) ? void_misuse("the payload", t) : NULL;
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            if (is_void(t->func.param_types[i])) return void_misuse("a parameter", t);
        return NULL;
    case TYPE_STRUCT:
        for (int i = 0; i < t->struc.field_count; i++) {
            if (!is_void(t->struc.fields[i].type)) continue;
            if (t->struc.is_tuple) return void_misuse("an element", t);
            return str_sprintf("field '%s' of '%s' is void, which is not a value type",
                               t->struc.fields[i].name, type_name(t));
        }
        return NULL;
    case TYPE_UNION:
        for (int i = 0; i < t->unio.variant_count; i++)
            if (is_void(t->unio.variants[i].payload))
                return str_sprintf("the payload of '%s' in '%s' is void, which is not a value type",
                                   t->unio.variants[i].name, type_name(t));
        return NULL;
    CASE_TYPE_PRIMITIVES:
    case TYPE_RESULT:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_STUB:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return NULL;
}

static int max_arg_depth(Type **args, int count, int m) {
    for (int i = 0; i < count; i++) {
        int d = type_arg_depth(args[i]);
        if (d > m) m = d;
    }
    return m;
}

int type_arg_depth(Type *t) {
    diag_stack_check_here();
    if (!t) return 0;
    switch (t->kind) {
    case TYPE_POINTER:     return 1 + type_arg_depth(t->pointer.pointee);
    case TYPE_SLICE:       return 1 + type_arg_depth(t->slice.elem);
    case TYPE_OPTION:      return 1 + type_arg_depth(t->option.inner);
    case TYPE_RESULT:      return 1 + type_arg_depth(t->result.inner);
    case TYPE_FIXED_ARRAY: return 1 + type_arg_depth(t->fixed_array.elem);
    case TYPE_FUNC: case TYPE_C_FUNC:
        return 1 + max_arg_depth(t->func.param_types, t->func.param_count,
                                 type_arg_depth(t->func.return_type));
    case TYPE_STRUCT: return 1 + max_arg_depth(t->struc.type_args, t->struc.type_arg_count, 0);
    case TYPE_UNION:  return 1 + max_arg_depth(t->unio.type_args, t->unio.type_arg_count, 0);
    case TYPE_STUB:   return 1 + max_arg_depth(t->stub.type_args, t->stub.type_arg_count, 0);
    CASE_TYPE_PRIMITIVES:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return 1; /* primitives, type vars, any* */
}

static const char *const SLICE_MEMBERS[]  = { "len", "ptr" };
static const char *const OPTION_MEMBERS[] = { "is_some", "is_none" };
static const char *const RESULT_MEMBERS[] = { "is_ok", "is_err" };

const char *const *type_builtin_members(Type *t, int *count) {
    *count = 2;
    switch (t ? t->kind : TYPE_ERROR) {
    case TYPE_SLICE:  return SLICE_MEMBERS;
    case TYPE_OPTION: return OPTION_MEMBERS;
    case TYPE_RESULT: return RESULT_MEMBERS;
    default: *count = 0; return NULL;
    }
}

Type *type_builtin_member_type(Arena *a, Type *t, const char *name) {
    int n;
    const char *const *members = type_builtin_members(t, &n);
    for (int i = 0; i < n; i++) {
        if (strcmp(members[i], name) != 0) continue;
        if (t->kind != TYPE_SLICE) return type_bool();
        if (i == 0) return type_int64();                    /* len */
        Type *p = type_pointer(a, t->slice.elem);            /* ptr */
        return t->is_const ? type_make_const(a, p) : p;
    }
    return NULL;
}

int type_fixed_int_bits(Type *t) {
    if (!t) return 0;
    switch (t->kind) {
    case TYPE_INT8:  case TYPE_UINT8:  return 8;
    case TYPE_INT16: case TYPE_UINT16: return 16;
    case TYPE_INT32: case TYPE_UINT32: return 32;
    case TYPE_INT64: case TYPE_UINT64: return 64;
    default: return 0;
    }
}

bool type_enum_count_is(Type *t, const char *name) {
    return t && t->kind == TYPE_ENUM && strcmp(name, ENUM_COUNT_PROPERTY) == 0;
}

/* The one list of numeric type properties (an enum's is type_enum_count_is). Every reader (type checking, the
 * per-instance check, editor completion) goes through type_property_type. */
static const struct {
    const char *name;
    bool float_only;
} TYPE_PROPERTIES[] = {
    { "bits", false }, { "min", false }, { "max", false },
    { "epsilon", true }, { "nan", true }, { "inf", true }, { "neg_inf", true },
};

int type_property_count(void) {
    return (int)(sizeof TYPE_PROPERTIES / sizeof TYPE_PROPERTIES[0]);
}

const char *type_property_name(int i) {
    return TYPE_PROPERTIES[i].name;
}

Type *type_property_type(Type *t, const char *prop) {
    bool is_var = t->kind == TYPE_TYPE_VAR;
    if (!is_var && !type_is_integer(t) && !type_is_float(t)) return NULL;
    for (int i = 0; i < type_property_count(); i++) {
        if (strcmp(TYPE_PROPERTIES[i].name, prop) != 0) continue;
        if (TYPE_PROPERTIES[i].float_only && !is_var && !type_is_float(t)) return NULL;
        return strcmp(prop, "bits") == 0 ? type_int32() : t;
    }
    return NULL;
}

const char *type_property_c(Type *t, const char *prop) {
    TypeKind k = t->kind;
    bool is_int = type_is_integer(t);
    bool is_float = type_is_float(t);
    if (!is_int && !is_float) return NULL;

    if (strcmp(prop, "bits") == 0) {
        switch (k) {
        case TYPE_INT8: case TYPE_UINT8:   return "8";
        case TYPE_INT16: case TYPE_UINT16: return "16";
        case TYPE_INT32: case TYPE_UINT32: case TYPE_FLOAT32: return "32";
        case TYPE_INT64: case TYPE_UINT64: case TYPE_FLOAT64: return "64";
        case TYPE_ISIZE: case TYPE_USIZE: return "((int32_t)(sizeof(ptrdiff_t)*8))";
        default: return NULL;
        }
    }
    if (is_int) {
        if (strcmp(prop, "min") == 0) {
            switch (k) {
            case TYPE_INT8:   return "INT8_MIN";
            case TYPE_INT16:  return "INT16_MIN";
            case TYPE_INT32:  return "INT32_MIN";
            case TYPE_INT64:  return "INT64_MIN";
            case TYPE_UINT8:  return "((uint8_t)0)";
            case TYPE_UINT16: return "((uint16_t)0)";
            case TYPE_UINT32: return "((uint32_t)0)";
            case TYPE_UINT64: return "((uint64_t)0)";
            case TYPE_ISIZE:  return "PTRDIFF_MIN";
            case TYPE_USIZE:  return "((size_t)0)";
            default: return NULL;
            }
        }
        if (strcmp(prop, "max") == 0) {
            switch (k) {
            case TYPE_INT8:   return "INT8_MAX";
            case TYPE_INT16:  return "INT16_MAX";
            case TYPE_INT32:  return "INT32_MAX";
            case TYPE_INT64:  return "INT64_MAX";
            case TYPE_UINT8:  return "UINT8_MAX";
            case TYPE_UINT16: return "UINT16_MAX";
            case TYPE_UINT32: return "UINT32_MAX";
            case TYPE_UINT64: return "UINT64_MAX";
            case TYPE_ISIZE:  return "PTRDIFF_MAX";
            case TYPE_USIZE:  return "SIZE_MAX";
            default: return NULL;
            }
        }
        return NULL;
    }
    /* Float properties */
    bool is_f32 = (k == TYPE_FLOAT32);
    if (strcmp(prop, "min") == 0) return is_f32 ? "FLT_MIN" : "DBL_MIN";
    if (strcmp(prop, "max") == 0) return is_f32 ? "FLT_MAX" : "DBL_MAX";
    if (strcmp(prop, "epsilon") == 0) return is_f32 ? "FLT_EPSILON" : "DBL_EPSILON";
    /* The builtins, not <math.h>'s NAN and INFINITY: DJGPP defines those as
     * variables, which no constant's initializer may read. */
    if (strcmp(prop, "nan") == 0) return is_f32 ? "__builtin_nanf(\"\")" : "__builtin_nan(\"\")";
    if (strcmp(prop, "inf") == 0) return is_f32 ? "__builtin_inff()" : "__builtin_inf()";
    if (strcmp(prop, "neg_inf") == 0) return is_f32 ? "(-__builtin_inff())" : "(-__builtin_inf())";
    return NULL;
}
