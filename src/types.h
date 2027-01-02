#pragma once
#include "common.h"
#include "diag.h"   /* SrcLoc (StructField/UnionVariant carry a source loc) */
#include "token.h"  /* TokenKind: const_binary_op takes the operator */

typedef enum {
    TYPE_INT8,
    TYPE_INT16,
    TYPE_INT32,
    TYPE_INT64,
    TYPE_UINT8,
    TYPE_UINT16,
    TYPE_UINT32,
    TYPE_UINT64,
    TYPE_ISIZE,
    TYPE_USIZE,
    TYPE_FLOAT32,
    TYPE_FLOAT64,
    TYPE_BOOL,
    TYPE_VOID,
    TYPE_POINTER,
    TYPE_SLICE,
    TYPE_OPTION,
    TYPE_RESULT,
    TYPE_FUNC,       /* (A) -> R: a function value, { code, context } */
    TYPE_C_FUNC,     /* extern (A) -> R: a C function pointer, one code address. Shares
                        TYPE_FUNC's payload (`func`), whose types are all C's */
    TYPE_STRUCT,
    TYPE_UNION,
    TYPE_ENUM,
    TYPE_ANY_PTR,
    TYPE_TYPE_VAR,
    TYPE_FIXED_ARRAY, /* fixed-size inline array: T[N] */
    TYPE_CONST_INT,  /* a resolved compile-time integer used as a generic argument (wide<256>) */
    TYPE_CONST_EXPR, /* a symbolic const-generic expression over const params (wide<'n * 2>);
                        folds to TYPE_CONST_INT at substitution time. Its tree holds
                        only integer and bool literals, const-parameter references,
                        and the prefix, binary and cast nodes const_expr_node_ok
                        admits (pass2 normalizes to exactly these); the readers in
                        types.c (const_expr_eq, const_expr_print, const_expr_subst,
                        const_expr_eval) each handle every one */
    TYPE_STUB,       /* unresolved type reference: name only, resolved by pass1/pass2 */
    TYPE_ERROR,      /* poison type for error recovery */
    TYPE_NEVER,      /* bottom type: return/break/continue; absorbed by any branch sibling */
    TYPE_UNRESOLVED, /* a recursive function's return type while it is being inferred
                        (pass2, "Recursive return types"). No type once pass2 is done.
                        Absorbed by any branch sibling, like TYPE_NEVER. */

    TYPE_COUNT       /* the number of kinds, not a kind */
} TypeKind;

/* The case labels of the scalar primitive kinds, for a switch that lists every
 * TypeKind: `CASE_TYPE_PRIMITIVES: return ...;` */
#define CASE_TYPE_PRIMITIVES                                              \
    case TYPE_INT8: case TYPE_INT16: case TYPE_INT32: case TYPE_INT64:   \
    case TYPE_UINT8: case TYPE_UINT16: case TYPE_UINT32: case TYPE_UINT64: \
    case TYPE_ISIZE: case TYPE_USIZE: case TYPE_FLOAT32: case TYPE_FLOAT64: \
    case TYPE_BOOL: case TYPE_VOID

typedef struct Type Type;
typedef struct StructField StructField;
typedef struct UnionVariant UnionVariant;
typedef struct EnumVariant EnumVariant;

/* Kind of a generic parameter: a type variable ('a used in a type position) or
 * a const (value) parameter ('n used in a size/value position). GP_UNKNOWN is a
 * transient state during pass1/pass2 kind inference; unconstrained params
 * finalize to GP_TYPE. Stored as uint8_t arrays parallel to type_params. */
typedef enum { GP_TYPE = 0, GP_CONST = 1, GP_UNKNOWN = 2 } GenParamKind;

struct StructField {
    const char *name;
    Type *type;
    SrcLoc loc;     /* source loc of the field name (editor go-to-definition); {0} if synthesized */
    /* A bit-layout struct's field (`at lo..hi`): the half-open bit range in the
     * backing integer, bit 0 its least significant. has_bits says `at` was
     * written; pass1 rejects it on any other struct. */
    bool has_bits;
    int bit_lo, bit_hi;
    SrcLoc bits_loc;
};

struct UnionVariant {
    const char *name;
    Type *payload;  /* NULL if no payload */
    SrcLoc loc;     /* source loc of the variant name (editor go-to-definition); {0} if synthesized */
};

struct EnumVariant {
    const char *name;
    uint64_t value_bits;  /* variant value as two's-complement bits truncated to the repr width
                             (canonical form: duplicate detection and codegen both read this) */
    bool negative;        /* explicit negative literal (parser); pass1 range-checks against repr */
    bool has_explicit;    /* declared `= N`; pass1 auto-numbers the rest C-style (prev+1) */
    SrcLoc loc;           /* source loc of the variant name (editor go-to-definition/doc) */
};

struct Type {
    TypeKind kind;
    const char *alias;  /* display name override (e.g. "str" for u8[], "cstr" for u8*) */
    bool is_const;      /* const qualifier for pointer/slice types */
    union {
        struct { Type *pointee; } pointer;
        struct { Type *elem; } slice;
        struct { Type *inner; } option;
        struct { Type *inner; } result;   /* T!: ok(T) | err(i32); repr { int32_t err; T value; } */
        struct {
            Type **param_types;
            int param_count;
            Type *return_type;
            bool is_variadic;
            bool is_seq;                /* (A) -> seq<T>, a function that yields. The type is
                                           that of its code: a last parameter (T) -> bool takes
                                           each element, and the result says whether the
                                           sequence ran to its end (type_seq_func) */
            const char **type_params;   /* explicit type var names (e.g. "'a", "'b"), NULL if none */
            int type_param_count;
        } func;
        struct {
            const char *name;
            const char *qualified_name;  /* fully qualified FC path (e.g. "std::data.array_list") */
            const char *c_name;         /* C struct/union tag name for extern types, NULL for normal */
            bool is_c_union;            /* true for extern union (untagged C union layout) */
            bool is_tuple;              /* true for synthesized tuple structs (fields e0..eN-1, display "{...}") */
            bool is_packed;             /* `packed struct`: no padding, alignment 1 */
            Type *bits_repr;            /* `struct x of R`: a bit-layout struct, represented
                                           as the integer R (fields carry bit ranges); else NULL */
            StructField *fields;
            int field_count;
            Type **type_args;
            int type_arg_count;
            struct Symbol *resolved_sym; /* template type symbol, set by pass1/pass2; used by mono to avoid symtab re-lookup */
        } struc;
        struct {
            const char *name;
            const char *qualified_name;  /* fully qualified FC path (e.g. "geometry.shape") */
            UnionVariant *variants;
            int variant_count;
            Type **type_args;
            int type_arg_count;
            struct Symbol *resolved_sym; /* template type symbol, set by pass1/pass2; used by mono to avoid symtab re-lookup */
        } unio;
        struct {
            const char *name;            /* mangled C name (fc__difficulty / fc__m__door_lock) */
            const char *qualified_name;  /* fully qualified FC path for diagnostics */
            Type *repr;                  /* underlying type: i8..u64 singleton; i32 default */
            EnumVariant *variants;
            int variant_count;
            struct Symbol *resolved_sym; /* set by pass1/pass2 */
        } enu;
        struct {
            Type *elem;
            int64_t size;    /* concrete element count; valid when size_ref == NULL */
            Type *size_ref;  /* symbolic size (TYPE_TYPE_VAR const param or TYPE_CONST_EXPR)
                                inside a generic template; NULL once concrete */
        } fixed_array;
        struct { const char *name; } type_var;
        struct { int64_t value; } const_int;              /* TYPE_CONST_INT */
        struct { struct Expr *expr; } const_expr;         /* TYPE_CONST_EXPR */
        /* TYPE_STUB: unresolved type reference created by the parser.
         * Resolved to the struct, union or enum type it names by pass1/pass2. */
        struct {
            const char *name;
            const char *qualified_name;
            Type **type_args;
            int type_arg_count;
            /* Set when monomorphization renames a concrete generic stub in
             * place to its instance name (box<i32> -> box__3_i32, keeping the
             * arguments): the template's base name, so the instance name can
             * be derived again without mangling twice. NULL otherwise. */
            const char *base_name;
        } stub;
    };
};

/* Get singleton types for primitives */
Type *type_int8(void);
Type *type_int16(void);
Type *type_int32(void);
Type *type_int64(void);
Type *type_uint8(void);
Type *type_uint16(void);
Type *type_uint32(void);
Type *type_uint64(void);
Type *type_isize(void);
Type *type_usize(void);
Type *type_float32(void);
Type *type_float64(void);
Type *type_bool(void);
Type *type_void(void);
Type *type_str(void);
Type *type_cstr(void);
Type *type_const_str(void);
Type *type_const_cstr(void);
Type *type_char(void);
Type *type_error_code(void);
Type *type_any_ptr(void);
Type *type_error(void);
Type *type_never(void);
Type *type_unresolved(void);
bool type_is_error(Type *t);
bool type_is_never(Type *t);
bool type_is_unresolved(Type *t);
bool type_is_const(Type *t);

/* Type construction */
Type *type_pointer(Arena *a, Type *pointee);
Type *type_slice(Arena *a, Type *elem);
Type *type_option(Arena *a, Type *inner);

/* The type (params) -> seq<elem>, which a function that yields has. */
Type *type_seq_func(Arena *a, Type **params, int count, Type *elem);
/* What a function of type `t` yields, or NULL if it is no such type. */
Type *type_seq_func_elem(const Type *t);
/* How many parameters of the function type `t` the source writes. */
int type_written_params(const Type *t);

Type *type_result(Arena *a, Type *inner);
Type *type_fixed_array(Arena *a, Type *elem, int64_t size);

/* Alias type helpers: str = uint8[], cstr = uint8* */
bool is_str_type(Type *t);
bool is_cstr_type(Type *t);

/* Copy and const helpers */
Type *type_copy(Arena *a, Type *t);
/* Recursive copy: fresh nodes for every constructor + fresh field/variant/param
 * arrays (leaves and type_args shared). Use when a copy will be mutated in place
 * by mono name canonicalization and must not alias a live/template subtree. */
Type *type_deep_copy(Arena *a, Type *t);
Type *type_make_const(Arena *a, Type *t);
Type *type_strip_const(Arena *a, Type *t);

/* Queries */
bool type_is_integer(Type *t);
/* A bit-layout struct (`struct x of R`): its value is the integer R. */
bool type_is_bits_struct(Type *t);
/* A `packed struct` (alignment 1, no padding). */
bool type_is_packed_struct(Type *t);
bool type_is_signed(Type *t);
bool type_is_unsigned(Type *t);
bool type_is_float(Type *t);
bool type_is_numeric(Type *t);
bool type_eq(Type *a, Type *b);
/* Whether `fn` is an FC function type and `cfn` the C function pointer type of
 * the same signature. */
bool type_c_func_of(Type *fn, Type *cfn);
bool type_eq_ignore_const(Type *a, Type *b);
const char *type_name(Type *t);

/* The C spelling of built-in property `prop` of numeric type `t` (`i32.max` is
 * INT32_MAX, `f64.nan` is ((double)NAN), `u8.bits` is 8), or NULL when `t` has
 * no such property. */
const char *type_property_c(Type *t, const char *prop);

/* The built-in members of a value: a slice's `len` and `ptr`, an option's
 * `is_some` and `is_none`, a result's `is_ok` and `is_err`. None is
 * assignable. type_builtin_members lists `t`'s (NULL when it has none);
 * type_builtin_member_type types one (NULL when `t` has no such member). */
const char *const *type_builtin_members(Type *t, int *count);
Type *type_builtin_member_type(Arena *a, Type *t, const char *name);

/* The width in bits of a fixed-width integer type (i8..u64), or 0 for any
 * other type, including isize/usize, whose width is the target's. */
int type_fixed_int_bits(Type *t);

/* Whether `E.name` names enum type `t`'s variant-count property, an i32
 * constant: `count`, which no variant or companion module member may be
 * named (pass1 reports one). The one statement of the rule, for type
 * checking, constant folding and editor completion. */
#define ENUM_COUNT_PROPERTY "count"
bool type_enum_count_is(Type *t, const char *name);

/* The static properties of the numeric types (i32.min, f64.nan, 'a.bits), by
 * index, for listing them. */
int type_property_count(void);
const char *type_property_name(int i);

/* The type of property `prop` of `t`: i32 for `bits`, `t` itself for the
 * others. NULL when `t` has no such property. For a type variable, whether any
 * numeric type has it (each instance is checked again with its own type). */
Type *type_property_type(Type *t, const char *prop);

/* An instantiation spelled the way the user writes it, "uwide<100>", for a
 * diagnostic. `name` may be a mangled C name, reduced to its last component
 * by mangled_source_name. Caller frees. */
char *type_inst_display(const char *name, Type **args, int count);

/* What is wrong with `t` when void stands where it needs a value type, as a type
 * argument can put it: "the element type of 'void[]' is void, which is not a value
 * type". NULL when nothing is. Looks at what `t` is made of directly, not deeper:
 * void may be a function's return type and the payload of `void!`. Caller frees. */
char *type_void_misuse(Type *t);

/* The structural nesting depth of a type argument: the axis along which a
 * divergent instantiation grows. It recurses through wrapper constructors and
 * generic type arguments but never into struct/union fields, which the
 * definition bounds; that also keeps it finite on by-value-recursive types. */
int type_arg_depth(Type *t);

/* Implicit widening: can 'from' widen to 'to' without explicit cast? A
 * function type widens to its C function pointer type (type_c_func_of), also
 * inside an option; which values do is pass2's to judge (wrap_widen). */
bool type_can_widen(Type *from, Type *to);
/* The widenings that change no bits: identical types, added const, and a
 * typed pointer to any*; inside an option or a result too, and (const alone)
 * in a function's parameters and result. */
bool type_widen_repr_preserving(Type *from, Type *to);
/* Whether `from` widens to `to` by gaining `const` alone, or is `to`. */
bool type_gains_const(Type *from, Type *to);

/* Find the common (wider) numeric type for two types, or NULL if no widening possible */
Type *type_common_numeric(Type *a, Type *b);

/* The underlying integer type of an enum (its declared repr); identity for all other types. */
Type *type_enum_underlying(Type *t);

/* The type a numeric literal's suffix names: an integer suffix ("i8" ...
 * "usize"; an empty one is i32) or a float suffix ("f32", "f64"), or NULL for
 * anything else. The lexer rejects a literal whose suffix these do not name,
 * and the parser types the literal by them. */
Type *type_from_int_suffix(const char *suffix, int len);
Type *type_from_float_suffix(const char *suffix, int len);

/* Map a type name string (e.g., "i32", "bool", "str") to a type, or NULL */
Type *type_from_name(const char *s, int len);
/* The built-in type names type_from_name recognizes, for tools that list
 * them (editor completion). */
int type_primitive_count(void);
const char *type_primitive_name(int i);

/* Type variable constructor */
Type *type_type_var(Arena *a, const char *name);

/* Const-generic constructors */
Type *type_const_int(Arena *a, int64_t value);
Type *type_const_expr(Arena *a, struct Expr *expr);
Type *type_fixed_array_sym(Arena *a, Type *elem, Type *size_ref);

/* True for TYPE_CONST_INT / TYPE_CONST_EXPR (a value argument, not a type). */
bool type_is_const_arg(Type *t);

/* Evaluate a fixed array's size: concrete `size`, or a fully-substituted
 * size_ref (TYPE_CONST_INT). Returns false if still symbolic. */
bool type_fixed_array_size(Type *t, int64_t *out);

/* The rule on a length known at compile time, shared by every construct that
 * states one: a slice literal's length, a fixed array's size (which must also
 * be positive) and a string literal's byte count. NULL when `n` is valid,
 * else the diagnostic (malloc'd), naming the length as `what`. */
char *static_length_error(const char *what, int64_t n, bool must_be_positive);

/* Mask a 64-bit value to `width` bits, sign-extending back to 64 if signed. */
uint64_t const_mask_extend(uint64_t v, int width, bool is_signed);

typedef enum { CONST_OP_OK, CONST_OP_DIV_ZERO, CONST_OP_UNSUPPORTED } ConstOpStatus;

/* `l op r` on constant operands, with the semantics the generated code has at
 * run time. Arithmetic and bitwise operators work on `width`-bit operands of
 * the given signedness: the result wraps, a shift count is masked to
 * width - 1, a signed right shift is arithmetic, and a signed x / -1 wraps
 * (x % -1 is 0). A comparison compares the operands, as given, signed or
 * unsigned; comparisons, && and || yield 0 or 1. Values are 64-bit patterns
 * (a narrower value sign- or zero-extended). Every const evaluator in the
 * compiler goes through this, so they agree with each other and with the C. */
ConstOpStatus const_binary_op(TokenKind op, uint64_t l, uint64_t r, int width,
                              bool is_signed, uint64_t *out);

/* Whether const_binary_op's `op` yields a truth value (a comparison, && or
 * ||), evaluated at its operands' type rather than at its own. */
bool const_op_yields_bool(TokenKind op);

/* `op v` for a prefix operator on a constant: `-` and `~` on a `width`-bit
 * value of the given signedness (wrapping), `!` on a truth value (0 or 1).
 * CONST_OP_UNSUPPORTED for any other operator. */
ConstOpStatus const_unary_op(TokenKind op, uint64_t v, int width, bool is_signed,
                             uint64_t *out);

/* Whether a constant expression may use `op`: exactly the operators
 * const_binary_op and const_unary_op evaluate, so every evaluator and the
 * checks on what a const expression may contain share one list. */
bool const_binary_op_supported(TokenKind op);
bool const_unary_op_supported(TokenKind op);

/* `v` converted to the fixed-width integer type `target` (truncated, then
 * sign- or zero-extended to 64 bits). False when `target` is not a
 * fixed-width integer type, the only cast a constant expression may make. */
bool const_cast_value(Type *target, uint64_t v, uint64_t *out);

/* Evaluate a const-arg carrier (TYPE_CONST_INT / TYPE_CONST_EXPR / a const
 * param TYPE_TYPE_VAR) under name-to-Type bindings where const params bind to
 * TYPE_CONST_INT. Context-free evaluation in the i64 domain of const arguments
 * and sizes (const_binary_op at 64 bits, signed; div-by-zero = error). Returns
 * false when still symbolic (no error) or on a hard failure (error stashed; see
 * const_eval_take_error). */
bool const_type_eval(Type *t, const char **var_names, Type **concrete,
                     int count, int64_t *out);

/* Evaluate `e`, a const expression that was type-checked as an ordinary
 * expression (a static_assert condition in a function body), under the same
 * bindings, with every node at its own type: the result is what the same
 * expression computes at run time, as it is for a concrete condition. A const
 * parameter is read as the i32 its expression type says, so its value must
 * fit. Same failure contract as const_type_eval. */
bool const_eval_typed(struct Expr *e, const char **var_names, Type **concrete,
                      int count, int64_t *out);

/* The length of slice literal `lit` (EXPR_ARRAY_LIT) under an instance's
 * bindings: the literal pass2 folded it to, or a size over const parameters.
 * Same failure contract as const_type_eval. */
bool slice_literal_len(const struct Expr *lit, const char **var_names, Type **concrete,
                       int count, int64_t *out);

/* Take (and clear) the last const-generic evaluation error, or NULL if none.
 * The caller owning a diagnostic site reports it with the returned loc. */
const char *const_eval_take_error(SrcLoc *loc);

/* Whether an error is waiting in that slot. The slot keeps the first failure,
 * so a site that substitutes only for a message drains the slot afterwards
 * exactly when it was empty before, leaving another site's error in place. */
bool const_eval_error_pending(void);

/* The struct, union or stub type that `t` embeds by value, looking through
 * fixed arrays, options and results; NULL when it embeds none (a pointer,
 * slice, function, scalar or enum). A struct or union holding such a value is
 * laid out after that type, and may not contain itself this way. */
Type *type_byval_aggregate(Type *t);

/* Whether an option over `inner` is null-sentinel: the inner type is a
 * pointer (`T*?`, `cstr?`, `any*?`), so the option is that bare pointer, with
 * NULL for none. Every other option is a { value, has_value } struct. */
bool option_inner_is_null_sentinel(const Type *inner);

/* Does this type need a generated eq function (as opposed to C native ==)? */
bool type_needs_eq_func(Type *t);

/* The same for `<`: a bit-layout struct, one integer to `==`, is ordered by its
 * fields. */
bool type_needs_cmp_func(Type *t);

/* Check if a type contains any type variables (recursively) */
bool type_contains_type_var(Type *t);

/* Field `name` of struct type `t`, or NULL: also when `t` is NULL or no struct.
 * The two below do the same for a union's and an enum's variants. Names are
 * interned, so they compare by pointer. */
StructField *type_struct_field(const Type *t, const char *name);
UnionVariant *type_union_variant(const Type *t, const char *name);
EnumVariant *type_enum_variant(const Type *t, const char *name);

/* The type arguments written on a struct, union or stub type, and how many;
 * none for any other type. */
Type **type_args_of(const Type *t, int *count);

/* Give `stub` the C name of the struct, union or enum type it refers to,
 * `named`, for codegen. Its qualified_name becomes that type's name in the
 * source, so that diagnostics and the editor never show `fc__weapon`. */
void type_stub_take_name(Type *stub, const Type *named);

/* Collect unique type variable names from a type in order of first appearance */
void type_collect_vars(Type *t, const char ***vars, int *count, int *cap);

/* Visit each type-variable occurrence in `t`, in order, with the kind its
 * position gives it: GP_TYPE in a type position, GP_CONST in an array size or
 * const expression. In the i-th type-argument slot of a named type (`named`,
 * a struct, union or stub) the kind is whatever the referenced declaration's
 * parameter is: `arg_kind` supplies it, or GP_UNKNOWN when it is NULL. */
typedef void (*TypeVarVisitFn)(const char *name, uint8_t kind, void *ctx);
typedef uint8_t (*TypeArgKindFn)(Type *named, int i, void *ctx);
void type_walk_vars(Type *t, TypeVarVisitFn visit, TypeArgKindFn arg_kind, void *ctx);

/* Like type_collect_vars, but also records each variable's inferred kind
 * (GP_TYPE for type positions, GP_CONST for size/value positions, GP_UNKNOWN
 * for positions whose kind depends on another symbol's params, e.g. a stub's
 * type-arg slot). A var seen in conflicting kinds sets *conflict_var to its
 * name (first conflict wins). `kinds` is a malloc'd/realloc'd array parallel
 * to `vars`, grown with the same cap. */
void type_collect_vars_kinds(Type *t, const char ***vars, uint8_t **kinds,
                             int *count, int *cap, const char **conflict_var);

/* Substitute type variables: replace TYPE_TYPE_VAR with concrete types */
Type *type_substitute(Arena *a, Type *t, const char **var_names, Type **concrete, int count);

/* Mangle a type name for use in C identifiers.
 * Returns a malloc'd string that the caller must free. */
char *mangle_type_name(Type *t);

/* The template name a generic struct, union or stub instance is spelled from:
 * the defining symbol's canonical name when the node records its symbol
 * (resolved_sym), a stub's recorded base when monomorphization has renamed it
 * in place, else the node's own name. Every place that names an instance
 * (mangle_type_name, the monomorphizer's discovery, codegen) takes the base
 * from here, so a registered instance and a reference to it agree. */
const char *instance_base_name(Type *t);

/* The interned C name of a generic instantiation: `base` "__" and each
 * argument's mangling, length-prefixed (box<i32> from base "fc__box" is
 * "fc__box__3_i32"). */
const char *mangle_generic_name(InternTable *intern,
                                const char *base, Type **type_args, int count);

/* The canonical interned name of a tuple struct, from its element types
 * ({i32, str} is "fc_tuple2__3_i323_str"). Structurally identical tuples share
 * the name, so two spellings of one tuple type emit one C struct. (type_eq
 * compares tuples field by field.) */
const char *tuple_canonical_name(InternTable *intern, StructField *fields, int n);

/* Construct a synthesized tuple struct type from element types (fields e0..eN-1).
 * Sets is_tuple=true; name/qualified_name are left for the canonicalizer/resolve_type. */
Type *type_tuple(Arena *a, Type **elems, int n);
