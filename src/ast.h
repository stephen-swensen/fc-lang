#pragma once
#include "token.h"
#include "types.h"
#include "diag.h"

/* ---- Provenance tracking for escape analysis ---- */

typedef enum {
    PROV_UNKNOWN,   /* default: function params, call returns, extern results */
    PROV_HEAP,      /* heap-allocated: alloc() results */
    PROV_ALLOCATOR, /* from an allocator: alloc(..., mem) results */
    PROV_ALLOC,     /* one of those two, not known which: a pointer loaded from
                     * memory alloc made, or a merge of both */
    PROV_STATIC,    /* static storage: string/cstring literals */
    PROV_OUTER,     /* in a closure: what it captured, of unknown origin. Differs from
                     * PROV_UNKNOWN only in what the closure stores there (FnFlow.to_outer) */
    PROV_STACK,     /* stack-allocated: &local, slice literals, interp strings, cstr casts */
    /* PROV_STACK + n, for n >= 1: stack storage the function reuses on every
     * iteration of its n-th enclosing loop (counted within the function), so
     * it lives for one iteration. A slice literal's backing, an interpolated
     * string's buffer and a capturing closure's context each have one slot per
     * site in the frame; a local declared in a loop body is one variable per
     * frame. PROV_STACK itself (n = 0) lives for the whole call. Always test
     * with prov_is_stack, never == PROV_STACK. */
    PROV_ENCLOSING = 1 << 20,   /* stack storage of a function around this one, which a
                                 * closure reaches through a capture */
    /* PROV_PARAMS + the number of a set of bits (ParamSet in pass2.c): what the
     * function was given, which is known only where it is called. Parameter i has
     * bit 4i for what it points into, and bit 4i + 1 for what is reached through
     * that: the elements of a slice or sequence, the pointers in a struct behind a
     * pointer. Bits 4i + 2 and 4i + 3 are the same two for what parameter i, a
     * function, returned. See "What a call does with its arguments" in pass2.c. */
    PROV_PARAMS = 1 << 28,
} Provenance;

enum {
    PROV_FRESH_LEVEL = 1 << 16,     /* the loop level of an element in its sequence's own
                                     * frame, until the loop that receives it is known */
};

static inline bool prov_is_stack(Provenance p) { return p >= PROV_STACK && p < PROV_PARAMS; }
static inline bool prov_is_params(Provenance p) { return p >= PROV_PARAMS; }
/* Memory alloc made, from the heap or an allocator. */
static inline bool prov_is_alloc(Provenance p) {
    return p == PROV_HEAP || p == PROV_ALLOCATOR || p == PROV_ALLOC;
}
/* The loop depth a stack value's storage is reused at (0: the whole call). */
static inline int prov_loop_level(Provenance p) {
    return p > PROV_STACK && p < PROV_ENCLOSING ? (int)(p - PROV_STACK) : 0;
}
static inline Provenance prov_stack_at(int loop_level) {
    return (Provenance)(PROV_STACK + (loop_level > 0 ? loop_level : 0));
}

/* What a function gives a parameter that is a function, over all its calls of it. */
typedef struct Applied {
    int param;
    struct Applied *next;
    bool resolving[2];                  /* the search for its result, or for what that holds,
                                         * is going on */
    int arg_count;
    struct { Provenance prov, held;     /* sets of parameters, or PROV_UNKNOWN */
             bool own;                  /* or something in the function's own frame */
    } args[];
} Applied;

/* What a function does with what its arguments point into, each a set of
 * parameters (PROV_PARAMS) or PROV_UNKNOWN for none. */
typedef struct FnFlow {
    Provenance result, result_held;     /* what its result may point into, and hold */
    Provenance to_static;               /* what it stores in static memory */
    Provenance to_alloc;                /* and in memory from alloc */
    Provenance to_outer;                /* and, a closure, in what the functions around it have */
    Applied *applied;                   /* the parameters it calls */
    int param_count;
    Provenance to_param[];              /* and in what each bit of a set stands for: two
                                         * for each parameter */
} FnFlow;

/* ---- Expression nodes ---- */

typedef enum {
    EXPR_INT_LIT,
    EXPR_FLOAT_LIT,
    EXPR_BOOL_LIT,
    EXPR_CHAR_LIT,
    EXPR_STRING_LIT,
    EXPR_CSTRING_LIT,
    EXPR_VOID_LIT,      /* void(): a void-typed expression */
    EXPR_IDENT,
    EXPR_BINARY,
    EXPR_UNARY_PREFIX,
    EXPR_UNARY_POSTFIX,
    EXPR_CALL,
    EXPR_FIELD,
    EXPR_INDEX,
    EXPR_SLICE,
    EXPR_CAST,
    EXPR_IF,
    EXPR_MATCH,
    EXPR_LOOP,
    EXPR_FOR,
    EXPR_BREAK,
    EXPR_CONTINUE,
    EXPR_RETURN,
    EXPR_BLOCK,
    EXPR_FUNC,
    EXPR_FN_INST,       /* an instance of a generic function, as a value. Pass2 makes it of
                           `name<Types>`, and of a
                           default's lambda that uses type variables, in a call that leaves
                           the argument out */
    EXPR_STRUCT_LIT,
    EXPR_TUPLE_LIT,     /* { expr, expr, ... }: positional anonymous tuple */
    EXPR_ARRAY_LIT,
    EXPR_SLICE_LIT,     /* T[] { ptr = expr, len = expr } */
    EXPR_ALLOC,
    EXPR_FREE,
    EXPR_SIZE_OF,
    EXPR_ALIGN_OF,
    EXPR_BIT_CAST,      /* bit_cast(T, x): reinterpret x's bits as scalar type T */
    EXPR_HASH,          /* hash(x): the built-in hash of a value, which agrees with ==. The
                           parser makes a call; check_call turns it into this */
    EXPR_ENUM_OF,       /* enum_of(E, x): checked integer-to-enum conversion, yields E? */
    EXPR_DEFAULT,
    EXPR_INTERP_STRING,
    EXPR_ASSIGN,
    EXPR_SOME,
    EXPR_OK,            /* ok(v): result construction, infers from payload */
    EXPR_ERR,           /* err(T, code): result construction, type-anchored like none(T) */
    EXPR_ERROR_NAME,    /* error_name(e): str? name of a declared error code */
    EXPR_DEREF_FIELD,   /* p.f through a pointer (pass2 rewrites EXPR_FIELD to this) */
    EXPR_LET,           /* let binding inside a block */
    EXPR_LET_DESTRUCT,  /* let { field = name, ... } = expr */
    EXPR_TYPE_VAR_REF,  /* 'a in expression position (for 'a.min etc.) */
    EXPR_ASSERT,
    EXPR_STATIC_ASSERT,  /* compile-time predicate; statement position, emits nothing */
    EXPR_DEFER,
    EXPR_IGNORE,       /* ignore expr: evaluate for effect, yield void */
    EXPR_YIELD,        /* yield v: hand an element to the consumer of a sequence. pass2 rewrites
                          this and yield_all as calls (see "Sequences" there), so neither
                          reaches a backend */
    EXPR_YIELD_ALL,    /* yield_all xs, yield_all a..b: each element of a sequence, slice or range */
    EXPR_ATOMIC_LOAD,   /* atomic_load_acquire(p) or volatile_load(p) */
    EXPR_ATOMIC_STORE,  /* atomic_store_release(p, v) or volatile_store(p, v) */
    EXPR_ATOMIC_RMW,    /* atomic_fetch_add/_sub(p, v), atomic_exchange(p, v),
                         * atomic_compare_exchange(p, expected, desired) */
    EXPR_ASM,           /* asm("template", ..., out(c, T), inout(c, e), in(c, e), clobber(r)) */
    EXPR_GUARD,         /* guarded/unguarded (precondition guards) or checked/unchecked (overflow) */
    EXPR_ERROR,         /* parse-error placeholder; carries only kind+loc. Exists only when
                           diag_error_count()>0, so it never reaches codegen. pass2 types it
                           as type_error() without a new diagnostic (the parser reported one). */
} ExprKind;

typedef struct Expr Expr;
typedef struct MatchArm MatchArm;
typedef struct Pattern Pattern;
typedef struct Param Param;
typedef struct FieldInit FieldInit;

struct Param {
    const char *name;
    const char *codegen_name;  /* unique C name minted by pass2 (see local_c_name) */
    Type *type;         /* parsed type annotation */
    SrcLoc loc;
    Expr *default_value;       /* `= expr` as written (pass2 checks it in place), or NULL */
    const char *default_text;  /* its source text, for the editor and diagnostics */
    int default_text_len;
    Expr *default_arg;         /* set by pass2 once the default is checked: what a call that
                                  leaves the argument out gets a copy of (const_clone_expr) */
    bool default_bad;          /* the default was wrong, which its declaration reported */
};

/* The name a call's argument is given with (`f(1, by = 2)`). */
typedef struct {
    const char *name;           /* NULL for an argument passed by position */
    SrcLoc loc;
    const Param *param;         /* the parameter it names, set by pass2 */
} ArgName;

typedef struct Capture {
    const char *name;           /* FC source name */
    const char *codegen_name;   /* C codegen name from outer scope */
    Type *type;
    Provenance prov;            /* provenance of the captured value, recorded at
                                   capture time so alloc(closure) can reject
                                   promoting a context that holds stack data */
    /* A `let mut` is captured by reference: the closure sees the variable
     * itself. `type` is then a pointer to it, the context holds that pointer,
     * and pass2 rewrote each use in the body to a dereference of it. The
     * creator fills the slot with the variable's address when it owns the
     * variable (`take_address`), and copies its own pointer when it is itself
     * a closure that captured the variable by reference. */
    bool by_ref;
    bool take_address;
} Capture;

struct FieldInit {
    const char *name;
    Expr *value;
};

typedef struct InterpSegment {
    bool is_literal;        /* true = literal text, false = format expression */
    const char *text;       /* literal text or format specifier string */
    int text_length;        /* length of text or spec */
    char conversion;        /* for format segments: 'd', 'x', 'f', 's', etc. */
    Expr *expr;             /* for format segments: the expression (NULL for literals) */
} InterpSegment;

/* One static_assert, a line in a struct/union body or a statement in a
 * function body: an instantiation predicate over const generic params. */
typedef struct StaticAssert {
    Expr *cond;
    const char *msg;        /* NUL-terminated literal content */
    SrcLoc loc;
    const char *owner;      /* source-level owner name for diagnostics
                               ("uwide", "from_u64"); decl names get mangled */
    bool judged;            /* condition was fully concrete (no const params)
                               and pass2 judged it once, up front. A type that
                               is never monomorphized still gets its verdict,
                               and mono_register does not judge it again per
                               instance */
    bool typed;             /* a function body's condition: type-checked as an
                               ordinary expression, so each instance evaluates
                               it at those types (const_eval_typed), as a
                               concrete condition is folded. A type body's
                               condition is evaluated in the i64 const domain
                               (const_type_eval), concrete or not */
} StaticAssert;

/* One operand of an asm expression. */
typedef enum { ASM_OUT, ASM_INOUT, ASM_IN, ASM_CLOBBER } AsmOpKind;
typedef enum { RMW_FETCH_ADD, RMW_FETCH_SUB, RMW_EXCHANGE, RMW_CAS } AtomicRmwOp;

typedef struct AsmOperand {
    AsmOpKind kind;
    const char *text;   /* the constraint (or clobbered register) literal's source text */
    int text_len;
    Type *type;         /* ASM_OUT: the declared type (resolved by pass2) */
    Expr *value;        /* ASM_IN / ASM_INOUT: the operand's value */
    SrcLoc loc;
} AsmOperand;

typedef struct FieldPattern {
    const char *name;       /* struct field name */
    Pattern *pattern;       /* inner pattern (binding, literal, nested struct, etc.) */
    Type *resolved_type;    /* filled by pass2: resolved type of this field */
} FieldPattern;

/* What introduced a local binding; diagnostics name it. */
typedef enum {
    BIND_LET,       /* let / let mut, including a destructuring let */
    BIND_PARAM,     /* a function parameter */
    BIND_FOR,       /* a for-loop variable */
    BIND_PATTERN,   /* a match-arm pattern binding */
} BindingKind;

/* The built-in functions whose names are predeclared, so a program's own hide
 * them. A call becomes an EXPR_HASH, or an EXPR_BINARY of TOK_COMPARE. */
typedef enum { BUILTIN_FN_NONE, BUILTIN_FN_HASH, BUILTIN_FN_COMPARE, BUILTIN_FN_COUNT } BuiltinFn;

struct Expr {
    ExprKind kind;
    SrcLoc loc;
    Type *type;         /* filled in by pass2 */
    Provenance prov;    /* filled in by pass2: storage provenance for escape analysis */
    /* Provenance of the values stored in this container, as distinct from
     * `prov`, which describes its backing store. A slice literal always lives
     * on the stack (`prov == PROV_STACK`) yet may hold heap or static values,
     * so an element load must not inherit the backing's tag. PROV_UNKNOWN
     * means "not tracked here" (function results, raw-parts slices, params). */
    Provenance elem_prov;
    bool checked;       /* pass2 checked this node before it made the tree around it, so the
                           check of that tree takes it as it is */
    union {
        /* EXPR_INT_LIT */
        struct { uint64_t value; Type *lit_type; bool out_of_range;
                 bool negative; /* value is the two's-complement pattern of a
                                   negated literal (or a negative constant) */ } int_lit;

        /* EXPR_FLOAT_LIT */
        struct { double value; Type *lit_type; bool out_of_range; bool underflow; } float_lit;

        /* EXPR_BOOL_LIT */
        struct { bool value; } bool_lit;

        /* EXPR_CHAR_LIT */
        struct { uint8_t value; } char_lit;

        /* EXPR_STRING_LIT */
        struct { const char *value; int length; } string_lit;

        /* EXPR_CSTRING_LIT */
        struct { const char *value; int length; } cstring_lit;

        /* EXPR_IDENT */
        struct {
            const char *name;
            const char *codegen_name;
            bool is_local;
            bool is_mut;
            struct Symbol *resolved_sym;       /* Symbol resolved by pass2 (module, struct, union, let) */
            struct Symbol *companion_module;   /* non-NULL when resolved_sym is a struct/union with a companion module */
            SrcLoc resolved_local_loc;         /* def loc of a resolved block-local binding (param, let, for-var,
                                                  match pattern) for editor go-to-def; {0} if global/unresolved */
            Expr *local_fn;                    /* the function a resolved block-local name declares
                                                  (a `let` of a lambda), else NULL */
            bool resolved_local_is_param;      /* the block-local is a function parameter; hover shows name: type
                                                  only (a param has no doc comment of its own to scan for) */
            BuiltinFn builtin_fn;             /* the built-in hash or compare */
            bool is_std_stream;                /* the built-in stdin, stdout or stderr (not a binding
                                                  that happens to share the name) */
            struct Expr *static_fn;            /* a local `let` bound to a static function
                                                  (fn_static_target): the expression naming
                                                  that function (set by pass2) */
            bool is_outer_static_fn;           /* a local static function named inside another
                                                  function: not captured, since its value is
                                                  a constant, so code names static_fn's */
            int binding_loop_level;            /* a local: the loop depth (within its
                                                  function) its binding was declared at;
                                                  its storage lives for one iteration there */
            uint8_t binding_kind;              /* a local: BindingKind of what declared it */
            bool is_capture;                   /* a local read across a lambda boundary */
            bool is_by_ref_capture;            /* the pointer a closure holds to a `let mut`
                                                  it captured by reference; pass2 wrapped this
                                                  ident in the dereference that stands for the
                                                  variable (see Capture.by_ref) */
        } ident;

        /* EXPR_BINARY */
        struct { TokenKind op; Expr *left; Expr *right; } binary;

        /* EXPR_UNARY_PREFIX */
        struct { TokenKind op; Expr *operand; } unary_prefix;

        /* EXPR_UNARY_POSTFIX: x! (unwrap-or-abort) and x? (propagation).
         * expr_text: operand source text for the unwrap abort message (x! only).
         * prop_fn_ret: for x?, the enclosing function's resolved return type,
         * stamped by pass2 once the body is checked; codegen builds the
         * early-return failure value (err(code)/none) at this type. */
        struct { TokenKind op; Expr *operand; const char *expr_text; int expr_text_len;
                 Type *prop_fn_ret; } unary_postfix;

        /* EXPR_CALL */
        struct {
            Expr *func;
            Expr **args;
            int arg_count;
            ArgName *arg_names;   /* one per arg, or NULL when all are passed by position */
            int *eval_order;      /* the args' indexes in the order they are evaluated (use
                                     call_eval_arg), or NULL when that is their own order. args
                                     is in written order until pass2 puts it in the parameters' */
            int default_count;    /* how many of the last args evaluated pass2 filled in from
                                     the callee's parameter defaults; the source has none of them */
            Type **type_args;
            int type_arg_count;
            bool is_indirect;     /* callee is a function value (fat pointer) */
            bool is_extern_call;  /* callee is an extern function (no _ctx) */
            bool is_seq_run;      /* made by pass2: runs the sequence function `func`, whose
                                     last argument is the consumer; yields a bool */
            bool is_self_tail;    /* set by pass2: the last act of the function it calls, with
                                     nothing left that needs the frame, so the backends start
                                     the body over (a generic one: when it is this instance) */
            bool bare_inst;       /* `name<Types>` as a value, with no '(': pass2 makes it an
                                     EXPR_FN_INST or rejects it */
            const char *mangled_name;   /* C function name for monomorphized call, NULL for non-generic */
            struct Symbol *resolved_callee; /* resolved in pass2, used by mono discovery */
        } call;

        /* EXPR_FIELD, EXPR_DEREF_FIELD */
        struct {
            Expr *object; const char *name; const char *codegen_name;
            SrcLoc name_loc;        /* source loc of the field-name token (editor queries) */
            Type **type_args;       /* explicit type args for generic variant: name<Types>.variant */
            int type_arg_count;
            Type *fixed_array_type; /* non-NULL if field is a fixed-size inline array (TYPE_FIXED_ARRAY) */
            bool is_variant_constructor; /* true when this is union variant construction, not field access */
            bool is_extern_const;       /* true when this is an extern constant (not a function) */
            bool is_type_property;      /* true for static type properties (i32.min, f64.nan, ...) */
            struct Symbol *resolved_member; /* for module-member access (mod.member): the resolved
                                               member Symbol, set in pass2; used by editor queries
                                               (go-to-definition). NULL for plain struct-field access. */
            struct Symbol *companion_module; /* set in pass2 when the member is a type sharing its
                                                name with a sibling module (a companion pair), so a
                                                chain through it (`a.t.m`) reaches the module */
        } field;

        /* EXPR_INDEX */
        struct { Expr *object; Expr *index; } index;

        /* EXPR_SLICE */
        struct { Expr *object; Expr *lo; Expr *hi; } slice;

        /* EXPR_CAST */
        struct {
            Type *target;
            Expr *operand;
            bool implicit;    /* true for a widening the checker inserted (wrap_widen),
                                 false for a cast the source spells. */
        } cast;

        /* EXPR_GUARD: two independent lexical axes sharing one node:
           - guard axis (guarded/unguarded): the value-precondition runtime guards
             (float-to-int saturation, integer divide/modulo zero check, slice bounds).
           - overflow axis (checked/unchecked): integer-overflow detection on
             `+ - *`, signed `/` at INT_MIN/-1, and lossy integer narrowing casts.
           is_overflow_axis selects which axis; enable is the polarity within it
           (guard axis: true=guarded; overflow axis: true=checked). */
        struct { Expr *body; bool is_overflow_axis; bool enable;
                 bool inherited;    /* made by pass2: carries the marker around a loop over a
                                       sequence into the loop's body */
        } guard;

        /* EXPR_IF */
        struct { Expr *cond; Expr *then_body; Expr *else_body; } if_expr;

        /* EXPR_LOOP */
        struct { Expr **body; int body_count;
                 int label;     /* non-zero (expand.c): a block, run once, that breaks with
                                   this label leave */
        } loop_expr;

        /* EXPR_FOR */
        struct {
            const char *var;        /* NULL when var_pattern is set */
            const char *var_codegen_name;   /* unique C name minted by pass2 */
            struct Pattern *var_pattern; /* non-NULL: destructure the element (PAT_TUPLE/PAT_STRUCT) */
            const char *elem_tmp;   /* codegen temp holding the element when destructuring */
            const char *index_var;  /* NULL without `at i` */
            const char *index_codegen_name; /* unique C name minted by pass2 */
            SrcLoc var_loc;         /* source loc of `var` (editor go-to-def); {0} if pattern/absent */
            SrcLoc index_var_loc;   /* source loc of `index_var` (editor go-to-def); {0} if absent */
            Expr *iter;             /* collection expr, or range start */
            Expr *range_end;        /* non-NULL for range iteration (lo..hi) */
            Expr **body;
            int body_count;
        } for_expr;

        /* EXPR_BREAK */
        struct { Expr *value; int label; /* the EXPR_LOOP it leaves; 0 for the innermost */ } break_expr;

        /* EXPR_RETURN */
        struct { Expr *value;
                 bool fails;    /* made by pass2 from x? in a loop body over a sequence: value
                                   is the failure, of the enclosing function's type */
        } return_expr;

        /* EXPR_BLOCK */
        struct { Expr **stmts; int count; } block;

        /* EXPR_FUNC */
        struct {
            Param *params;
            int param_count;
            Expr **body;
            int body_count;
            Capture *captures;      /* filled by pass2, NULL if non-capturing */
            int capture_count;
            const char *lifted_name; /* C function name for lambdas in expression position */
            const char *codegen_ctx_backing_name; /* hoisted _ctx_<lifted> backing local (capturing lambdas) */
            const char *self_codegen_name; /* non-NULL: self-recursive let binding's codegen name */
            bool self_referenced;          /* set by pass2 if the self name is actually used */
            bool heap_alloc;               /* set by pass2: alloc(lambda); the context goes to
                                              the heap at the alloc site, no stack backing hoisted */
            const char **explicit_type_vars;    /* <'a, 'b> prefix, NULL if implicit-only */
            int explicit_type_var_count;
            bool is_seq;                   /* the body has a yield: a sequence function. pass2
                                              appends the consumer to params */
            Type *seq_type;                /* a sequence function's type as calls see it, which
                                              returns seq<T>; `type` is the function emitted */
            bool for_breaks;              /* set by pass2, with for_body: a `break` leaves that loop */
            bool for_body;                 /* made by pass2: the body of a for over a sequence */
            Provenance yields, yields_held; /* a sequence function: what an element points into,
                                              and what it holds. The function's own frame is
                                              stack at PROV_FRESH_LEVEL */
            FnFlow *flow;                  /* NULL when it does nothing with its arguments that
                                              a call of it needs to know */
            bool has_self_tail;            /* set by pass2: a call in it has is_self_tail */
            bool links_frame;              /* set by pass2: it stores a pointer into its frame
                                              through a pointer, which its locals do not show */
            bool lends_frame;              /* set by pass2: it stores a pointer into its frame
                                              in memory the caller passed in */
            bool uses_seq;                 /* set by pass2 on an outermost function: it makes or
                                              loops over a sequence, for expand.c */
            struct Symbol *default_fn;     /* set by pass2 on a lambda in a parameter's default
                                              that uses type variables: the generic function
                                              it stands for (make_default_fns) */
        } func;

        /* EXPR_FN_INST */
        struct {
            struct Symbol *sym;
            Type **type_args;           /* one per type parameter of sym */
            int type_arg_count;
            const char *mangled_name;   /* C name; NULL while type_args hold type variables */
            Expr *name;                 /* the name as written; NULL for a default's lambda */
        } fn_inst;

        /* EXPR_STRUCT_LIT */
        struct {
            const char *type_name;
            FieldInit *fields;
            int field_count;
            struct Symbol *resolved_sym; /* resolved in pass2, used by mono discovery */
        } struct_lit;

        /* EXPR_TUPLE_LIT: { e0, e1, ... } positional anonymous tuple */
        struct {
            Expr **elems;
            int elem_count;
        } tuple_lit;

        /* EXPR_ARRAY_LIT: T[] { e0, ... }, T[] { len = n }, or both */
        struct {
            Type *elem_type;
            Expr *size_expr;    /* the length: the written `len`, or the
                                   element count as a literal */
            Expr **elems;
            int elem_count;
            const char *codegen_backing_name; /* non-NULL when a backing array was
                                                 lifted out of line: a file-scope
                                                 static (const context) or a
                                                 function-entry local (stack context,
                                                 reused per loop iteration) */
            bool is_const;      /* the head is `const T[]`: the elements are static
                                   read-only data (spec: "Read-only slice literals"),
                                   emitted `static const`; the slice header casts its
                                   .ptr, and FC rejects every write through it */
            bool in_function;   /* a `const` literal written in a function: its folded
                                   elements are that function's static data */
            struct Expr *backing_of;          /* a module constant's copy of a slice
                                                 literal another constant wrote, made when
                                                 that constant's value was substituted
                                                 (const_clone_expr): it is the same slice,
                                                 so it names the original's backing
                                                 rather than one of its own */
        } array_lit;

        /* EXPR_SLICE_LIT: T[] { ptr = expr, len = expr } */
        struct {
            Type *elem_type;    /* element type (e.g., uint8 for str) */
            Expr *ptr_expr;
            Expr *len_expr;
            bool  is_const;     /* written `const T[] { ... }`: a read-only view */
            bool  len_first;    /* written `{ len = ..., ptr = ... }`: len is
                                 * evaluated first */
            bool  len_nonneg;   /* pass2 proved len >= 0, so codegen skips the
                                 * negative-length runtime guard */
        } slice_lit;

        /* EXPR_ALLOC */
        struct {
            Type *alloc_type;     /* type to allocate (NULL for init-from-expr form) */
            Expr *size_expr;      /* element count of alloc(T[n]) or alloc(T[] { len = n }); NULL for single */
            Expr *init_expr;      /* init expression for alloc(expr); NULL for type-only */
            bool alloc_raw;       /* alloc(T[n]) -> T*?, rather than alloc(T[] { len = n }) -> T[]? */
            bool is_stack;        /* true for alloca(...): dynamic stack, no option, no free */
            bool copy;            /* alloc_copy(v), which copies a value that
                                     already exists, rather than alloc or alloca,
                                     which build a type or a literal; set by the
                                     parser */
            bool box;             /* set by pass2 when the value is stored into a
                                     new heap object (T*?): alloc of a struct,
                                     tuple or union literal, and alloc_copy of any
                                     value but a slice, string or closure */
            Expr *allocator;      /* alloc(..., mem): where the memory comes from; NULL for
                                     the heap. Evaluated before the rest. */
            Expr *closure_src;    /* set by pass2 for alloc_copy(f) where f is a local let bound
                                     to a capturing lambda: the lambda whose context layout
                                     the heap copy uses (init_expr stays the EXPR_IDENT) */
        } alloc_expr;

        /* EXPR_FREE */
        struct {
            Expr *operand;
            Expr *allocator;      /* free(p, mem); NULL for the heap */
        } free_expr;

        /* EXPR_SIZE_OF */
        struct { Type *target; } size_of_expr;

        /* EXPR_ALIGN_OF */
        struct { Type *target; } align_of_expr;

        /* EXPR_BIT_CAST: bit_cast(T, x) reinterprets x's bytes as scalar type T.
         * target and operand must be equal-size fixed-width scalars (checked in
         * pass2); no runtime failure mode, so no guard/checked variant. */
        struct { Type *target; Expr *operand; } bit_cast_expr;

        /* EXPR_HASH */
        struct { Expr *operand; } hash_expr;

        /* EXPR_ENUM_OF: enum_of(E, x), a membership-checked conversion of an
         * integer to enum E; yields E? (some on a declared value, none otherwise). */
        struct { Type *target; Expr *operand; } enum_of_expr;

        /* EXPR_DEFAULT */
        struct { Type *target; } default_expr;

        /* EXPR_INTERP_STRING */
        struct {
            InterpSegment *segments;
            int segment_count;
            bool is_cstr;       /* true for c"..." interpolation (cstr result) */
            const char *codegen_backing_name; /* non-NULL when the buffer size is a
                                                 compile-time constant and a fixed
                                                 backing array was hoisted to function
                                                 entry (reused per loop iteration)
                                                 instead of alloca'd each evaluation */
            int64_t backing_size;             /* byte budget N (excludes the NUL slot);
                                                 the hoisted array is uint8_t[N + 1] */
            bool wrapped;                     /* true when this interp is the direct init of
                                                 alloc(...)/alloca(...), which allows an
                                                 otherwise illegal unbounded (runtime-sized)
                                                 interpolation */
        } interp_string;

        /* EXPR_SOME */
        struct { Expr *value; } some_expr;

        /* EXPR_OK: ok(v), result construction, type inferred from payload */
        struct { Expr *value; } ok_expr;

        /* EXPR_ERR: err(T, code). T is the ok-payload type (the node's type is T!);
         * code is i32 and must be non-zero, since 0 is the ok tag (a compile error
         * when provably zero, a runtime guard otherwise, as for some(null)). */
        struct { Type *target; Expr *code; } err_expr;

        /* EXPR_ERROR_NAME: error_name(e), a str? holding the fully-qualified name of a
         * declared error code (some("file_io.not_found")), none for reserved-range and
         * negative codes. Backed by a static name table emitted only when used (or
         * unconditionally under --backtraces). */
        struct { Expr *code; } error_name_expr;

        /* EXPR_MATCH */
        struct {
            Expr *subject;
            MatchArm *arms;
            int arm_count;
        } match_expr;

        /* EXPR_ASSIGN */
        struct { Expr *target; Expr *value; } assign;

        /* EXPR_LET (block-local) */
        struct {
            const char *let_name;
            const char *codegen_name;   /* unique C name for shadowing */
            bool let_is_mut;
            Expr *let_init;
            Type *let_type;     /* filled by pass2 */
            SrcLoc let_name_loc;        /* source loc of the binding name (editor go-to-def) */
            bool made_up;               /* pass2's own: no `let` is written there */
        } let_expr;

        /* EXPR_LET_DESTRUCT */
        struct {
            Pattern *pattern;       /* PAT_STRUCT (named) or PAT_TUPLE (positional) */
            bool is_mut;
            Expr *init;
            Type *init_type;        /* filled by pass2 */
            const char *tmp_name;   /* codegen temp name for the RHS */
        } let_destruct;

        /* EXPR_TYPE_VAR_REF: 'a in expression position (for 'a.min etc.),
         * or a const generic param 'n used as a value (is_const_param, typed
         * i32; codegen emits the bound value as a literal). */
        struct { const char *name; bool is_const_param; } type_var_ref;

        /* EXPR_ASSERT */
        struct {
            Expr *condition;        /* must be bool */
            Expr *message;          /* optional str, NULL if single-arg */
            const char *expr_text;  /* source text of condition */
            int expr_text_len;
        } assert_expr;

        /* EXPR_STATIC_ASSERT: static_assert(const_expr, "msg"), checked at
         * compile time (immediately when concrete; per instantiation when the
         * condition uses const generic params), emits no code. */
        struct {
            Expr *condition;        /* restricted const-expr grammar */
            const char *msg;        /* string literal (guardrail: no computation) */
        } static_assert_expr;

        /* EXPR_DEFER */
        struct { Expr *value; } defer_expr;

        /* EXPR_IGNORE */
        struct { Expr *value; } ignore_expr;

        /* EXPR_YIELD, EXPR_YIELD_ALL */
        struct { Expr *value;
                 Expr *range_end;   /* yield_all lo..hi, else NULL */
                 bool is_tail;      /* the function's last act, set by pass2 */
        } yield_expr;

        /* EXPR_ATOMIC_LOAD: atomic_load_acquire(p), or volatile_load(p) when
         * is_volatile: one load through a pointer to a plain object */
        struct { Expr *ptr; bool is_volatile; } atomic_load;

        /* EXPR_ATOMIC_STORE: atomic_store_release(p, v), or volatile_store(p, v)
         * when is_volatile */
        struct { Expr *ptr; Expr *value; bool is_volatile; } atomic_store;

        /* EXPR_ATOMIC_RMW: a read-modify-write of *ptr, yielding the value
         * *ptr held before it. `value` is the operand (the expected value for
         * a compare-exchange), `desired` the compare-exchange's new value. */
        struct { Expr *ptr; Expr *value; Expr *desired; AtomicRmwOp op; } atomic_rmw;

        /* EXPR_ASM: the template's string literals (source text, joined with
         * "\n\t" when emitted) and the operands in written order. */
        struct {
            const char **lines;
            int *line_lens;
            int line_count;
            AsmOperand *ops;
            int op_count;
        } asm_expr;
    };
};

/* ---- Pattern nodes ---- */

typedef enum {
    PAT_WILDCARD,
    PAT_BINDING,
    PAT_INT_LIT,
    PAT_CHAR_LIT,
    PAT_BOOL_LIT,
    PAT_STRING_LIT,
    PAT_NONE,
    PAT_SOME,
    PAT_OK,
    PAT_ERR,
    PAT_CONST_PATH, /* group.member / mod.group.member: a declared error constant.
                       Resolved in pass2 and rewritten in place to PAT_INT_LIT with the
                       assigned code, so exhaustiveness/duplicate analysis and codegen
                       see a plain integer literal. */
    PAT_VARIANT,
    PAT_STRUCT,
    PAT_TUPLE, /* { a, b, ... }: positional tuple destructuring */
    PAT_OR,    /* p1 | p2 | ...: disjunction; every alternative binds the same names */
    PAT_ERROR, /* parse-error placeholder; treated like PAT_WILDCARD (matches anything, binds
                  nothing) so a malformed arm produces no spurious exhaustiveness cascade. */
} PatternKind;

struct Pattern {
    PatternKind kind;
    SrcLoc loc;
    union {
        /* PAT_BINDING. `name` stays the source spelling (diagnostics, LSP,
         * variant/enum rewrite); `codegen_name` is the unique C name pass2
         * mints so a binding can never collide with a codegen temporary, a
         * libc symbol, or a C keyword. */
        /* `type` is set by pass2 for a match arm's binding. In an or-pattern
         * the alternatives' bindings of one name share a codegen_name. */
        struct { const char *name; const char *codegen_name; Type *type; } binding;
        struct { uint64_t value; Type *lit_type; bool out_of_range; bool negative; } int_lit;
        struct { uint8_t value; } char_lit;
        struct { bool value; } bool_lit;
        struct { const char *value; int length; } string_lit;
        struct { const char **parts; int part_count; } const_path; /* PAT_CONST_PATH */
        struct {
            Pattern *inner;     /* over T for PAT_SOME and PAT_OK, over i32 for PAT_ERR */
            Type *ok_type;      /* PAT_OK with an inner: T, set by pass2; it is void in some
                                   instances of a generic body, where the pattern is an error */
        } some_pat;
        struct {
            const char *variant;
            Pattern *payload;   /* NULL if no payload */
        } variant;
        struct {
            FieldPattern *fields;
            int field_count;
        } struc;
        struct {
            Pattern **patterns;     /* positional element patterns */
            int pattern_count;
            Type **resolved_types;  /* filled by pass2: element type for each position */
        } tuple_pat;
        struct { Pattern **alts; int alt_count; } or_pat;
    };
};

struct MatchArm {
    Pattern *pattern;
    Expr *guard;        /* optional `when` boolean guard; NULL if absent */
    /* The pattern as or-free patterns in order, set by pass2 when the arm has
     * a guard and one value may match several of them: the guard is then tried
     * for each that matches. Otherwise NULL. */
    Pattern **tries;
    int try_count;
    Expr **body;
    int body_count;
    SrcLoc loc;
};

/* ---- Traversal ---- */

/* Call fn(child, ctx) for each direct subexpression of e, in source order,
 * skipping absent (NULL) children. Match arm guards, interpolation segments
 * and a slice literal's size are children too; types are not. Every kind is
 * listed explicitly, so adding an ExprKind is a -Wswitch warning in ast.c
 * instead of a subtree that some walker silently skips. A walker handles the
 * kinds it treats specially and passes every other node here. */
typedef void (*ExprVisitFn)(Expr *child, void *ctx);
void expr_for_each_child(Expr *e, ExprVisitFn fn, void *ctx);

/* The index in call.args of the k'th argument the call `e` evaluates: the
 * written ones in written order, then the defaults it leaves out. */
int call_eval_arg(const Expr *e, int k);

/* The type of the function `fn` as its callers see it: a sequence function's
 * (func.seq_type) is not `t`, the type of the function emitted for it. `fn` may
 * be NULL or no function, whose type is `t`. */
Type *fn_front_type(Type *t, const Expr *fn);

/* The direct subexpressions the source has at e, for a walk that reads the
 * source (editor queries, which module names which): a function's parameter
 * defaults are among them, and the arguments pass2 filled in from them at a
 * call are not. Every other walk uses expr_for_each_child, which sees the
 * program as it runs: a default is evaluated by the calls that use it. */
void expr_for_each_written_child(Expr *e, ExprVisitFn fn, void *ctx);

/* A copy of `e` and everything under it, as the parser made it: only for a
 * tree pass2 has not checked. Checking the copy leaves `e` as it was. The
 * written types are shared, since checking replaces them and does not change
 * them. */
Expr *expr_clone(Arena *a, const Expr *e);

/* The same children, for a search: true as soon as pred(child, ctx) is true
 * for one of them, false if it holds for none. */
typedef bool (*ExprPredFn)(Expr *child, void *ctx);
bool expr_any_child(Expr *e, ExprPredFn pred, void *ctx);

/* The same for the direct subpatterns of p. */
typedef void (*PatternVisitFn)(Pattern *child, void *ctx);
bool pattern_binds(Pattern *p);   /* whether p binds a name, at any depth */
void pattern_for_each_child(Pattern *p, PatternVisitFn fn, void *ctx);

/* ---- Declaration nodes ---- */

/* Extern error protocols: the `from <protocol>` tail on an extern function
 * returning T!. A closed set, one entry per well-defined C failure convention:
 * the protocol names the failure test and where the error code lives, and
 * codegen wraps the raw C return into the declared result at the call site.
 * Codes pass through unchanged, with no arithmetic (spec: "Extern error
 * protocols"). */
typedef enum {
    EXT_PROTO_NONE = 0,     /* no protocol declared */
    EXT_PROTO_ERROR,        /* malformed protocol clause; the parser already
                               reported it, so pass1 skips agreement checks */
    EXT_PROTO_ERRNO_NEG1,   /* errno(-1):        ret == -1   -> err(errno) */
    EXT_PROTO_ERRNO_NULL,   /* errno(null):      ret == NULL -> err(errno) */
    EXT_PROTO_STATUS,       /* status:           ret != 0    -> err(ret); void payload */
    EXT_PROTO_NEG_ERRNO,    /* neg_errno:        ret < 0     -> err(ret), raw */
    EXT_PROTO_HRESULT,      /* hresult:          ret < 0     -> err(ret), raw */
    EXT_PROTO_LASTERR_0,    /* last_error(0):    ret == 0    -> err(GetLastError()) */
    EXT_PROTO_LASTERR_NULL, /* last_error(null): ret == NULL -> err(GetLastError()) */
    EXT_PROTO_LASTERR_NEG1, /* last_error(-1):   ret == -1   -> err(GetLastError()) */
    EXT_PROTO_WSA_NEG1,     /* wsa_error(-1):    ret == -1   -> err(WSAGetLastError()) */
} ExternProtocol;

typedef enum {
    DECL_LET,
    DECL_STRUCT,
    DECL_UNION,
    DECL_ENUM,
    DECL_MODULE,
    DECL_IMPORT,
    DECL_EXTERN,
    DECL_NAMESPACE,
    DECL_ERROR,    /* parse-error placeholder for a malformed top-level/module declaration;
                      skipped by pass1 collect and the pass2 top loop, never reaches codegen. */
} DeclKind;

typedef struct Decl Decl;

/* One module segment written after the head of an import's `from` route
 * (`from a.b.c` has segments `b` and `c`). `sym` is what the segment resolved
 * to, stamped by pass1 where the import is processed, so editor queries read
 * the resolution rather than repeating it; NULL if the route did not resolve. */
typedef struct {
    const char *name;
    SrcLoc loc;
    struct Symbol *sym;
} ImportRouteSeg;

struct Decl {
    DeclKind kind;
    SrcLoc loc;
    bool is_private;
    union {
        /* DECL_LET */
        struct {
            const char *name;
            const char *codegen_name;   /* mangled C name for module members */
            bool is_mut;
            bool is_module_member;      /* true if declared inside a module body */
            Expr *init;
            /* An immutable non-function `let` bound to a static function
             * (fn_static_target), such as `let alias = inc`: the expression
             * naming that function (set by pass2). */
            struct Expr *static_fn;
            /* A generic function: its initializer is a function with a type
             * variable among its explicit ones or in a parameter type. Set by
             * pass1 (detect_generic_func), with the symbol's is_generic. */
            bool is_generic;
            Type *resolved_type;    /* filled by pass2 */
            /* Const-fold cache for module-member lets, filled lazily by the
             * const-expr gate in pass2. Zero-init is the unvisited state. */
            int const_fold_state;       /* CONST_FOLD_* in pass2.c: 0=unvisited,
                                           1=visiting, 2=done, 3=failed */
            Expr *const_fold_value;     /* folded literal tree (may be == init) */
            /* The initializer as written, kept when folding replaces `init`.
             * Checks about what the source refers to (module cycles) read it. */
            Expr *written_init;
            /* static_assert statements over const params in this (generic)
             * function's body, collected by pass2 for the per-instantiation
             * check in mono_register. */
            StaticAssert *static_asserts;   /* arena-backed */
            int static_assert_count;
            /* Entered at the prompt of an interactive session (fcc
             * --interactive). Its initializer runs when it is entered, after
             * everything entered before it, so it may be any expression: it
             * is the one `let` outside a function that is not a constant
             * (decl_is_static). */
            bool is_session;
            /* A statement entered at the prompt rather than a `let`: the
             * binding is `it` when the statement yields a value, and a void
             * or diverging statement binds nothing. */
            bool is_session_stmt;
            /* The recursive group this let is in: functions that call each
             * other, or a function that calls itself, with any constants the
             * calls go through (pass2's RecGroup, arena-backed). NULL for any
             * other let. */
            struct RecGroup *rec_group;
            bool is_checked;    /* pass2 has checked the initializer */
            int search;         /* the last search of the group's calls to come here */
            /* A member's type as the group's inference found it, before its
             * own check: a function's, whose return type is a cell the check
             * writes too. */
            Type *inferred;
            /* The names the parser saw referenced in the initializer, each
             * a bare name or a field access (parallel arrays, arena-backed),
             * and the field-access nodes, whose object the search resolves:
             * pass2's call-cycle search reads these instead of walking the
             * tree. ref_names is NULL for a let not parsed as a declaration. */
            const char **ref_names;
            const bool *ref_is_field;   /* EXPR_FIELD (else EXPR_IDENT) */
            int ref_count;
            Expr **ref_fields;          /* the EXPR_FIELD nodes, in order */
        } let;

        /* DECL_STRUCT */
        struct {
            const char *name;
            const char *c_name;     /* C struct/union tag name for extern types, NULL for normal */
            bool is_extern;         /* true for extern struct/union declarations */
            bool is_c_union;        /* true for extern union (untagged C union layout) */
            bool is_packed;         /* `packed struct` */
            Type *bits_repr;        /* `struct x of R`: the backing integer, else NULL */
            SrcLoc bits_repr_loc;
            bool layout_checked;    /* pass1's validate_struct_layout has run */
            StructField *fields;
            int field_count;
            const char **type_params;   /* type var names, e.g. ["'a", "'b"] */
            int type_param_count;
            uint8_t *param_kinds;       /* GenParamKind per param; NULL = all GP_TYPE */
            bool is_generic;
            StaticAssert *static_asserts;   /* instantiation predicates; checked in mono_register */
            int static_assert_count;
        } struc;

        /* DECL_UNION */
        struct {
            const char *name;
            UnionVariant *variants;
            int variant_count;
            const char **type_params;
            int type_param_count;
            uint8_t *param_kinds;       /* GenParamKind per param; NULL = all GP_TYPE */
            bool is_generic;
            StaticAssert *static_asserts;   /* instantiation predicates; checked in mono_register */
            int static_assert_count;
        } unio;

        /* DECL_ENUM: closed set of named integer constants over a declared repr.
         * variants is the same array pass1 wires into the TYPE_ENUM, so values
         * resolved there are visible everywhere. */
        struct {
            const char *name;
            Type *repr;             /* declared `of` repr (i8..u64); NULL = i32 default */
            EnumVariant *variants;
            int variant_count;
            bool values_resolved;   /* pass1 guard: value normalization runs once */
        } enu;

        /* DECL_MODULE */
        struct {
            const char *name;
            const char *ns_prefix;  /* namespace prefix (mangled, e.g. "acme__graphics"), NULL = global */
            const char *from_lib;   /* NULL unless module X from "lib" */
            const char *define_macro; /* NULL unless define "MACRO" "VALUE" */
            const char *define_value; /* NULL unless define present */
            Decl **decls;
            int decl_count;
            bool is_error_group;    /* true when this module was desugared from an `error`
                                       declaration: decls are synthesized i32-const lets whose
                                       init values pass1 assigns deterministically from 65536 */
        } module;

        /* DECL_IMPORT */
        struct {
            const char *name;
            const char *alias;
            const char *from_module;
            const char *from_namespace;
            bool is_wildcard;
            /* Token locations of the identifiers written in the statement, for
             * editor queries. `.line == 0` where the token is absent (a wildcard
             * has no name, an unaliased import no alias, `from ns::` no module). */
            SrcLoc name_loc;
            SrcLoc alias_loc;
            SrcLoc module_loc;
            /* What the statement resolved to, stamped by pass1 where the import
             * is processed (the single-resolution invariant: consumers read these
             * rather than re-resolving). `resolved_sym` is what `name` denotes
             * (and `alias`, which is only another spelling of it);
             * `resolved_companion` the module imported alongside a type of the
             * same name; `resolved_module` the module named in the `from` clause.
             * All NULL when the import did not resolve. `resolved_module` is the
             * head of the `from` route; the module the import reads from is the
             * route's last segment, i.e.
             * `route_count ? route[route_count-1].sym : resolved_module`. */
            struct Symbol *resolved_sym;
            struct Symbol *resolved_companion;
            struct Symbol *resolved_module;
            /* The `from` clause names a route of one or more modules. The head,
             * resolved in the enclosing scope, is `from_module`, and `route`
             * holds the segments written after it (`from a.b.c` has head "a"
             * and route {"b","c"}), each a module member of its predecessor, as
             * `.` navigates in expression position. Empty for the one-segment
             * form and for a bare `from ns::`. */
            ImportRouteSeg *route;
            int route_count;
        } import;

        /* DECL_EXTERN */
        struct {
            const char *name;
            const char *alias;
            Type *type;
            ExternProtocol protocol;  /* error protocol (`from <protocol>`);
                                         EXT_PROTO_NONE when absent */
        } ext;

        /* DECL_NAMESPACE */
        struct { const char *name; } ns;
    };
};

/* ---- Program ---- */

typedef struct Program {
    Decl **decls;
    int decl_count;
    /* The declarations the parser's pre-pass read as generic
     * (parser_collect_generic_names); pass1 checks it saw every generic one. */
    const char **generic_names;
    int generic_name_count;
} Program;

/* One Program holding every file's declarations in order. A file that does
 * not open with a namespace declaration is preceded by a namespace reset
 * (DECL_NAMESPACE with a NULL name), so a namespace never carries over from
 * one file to the next. A single file is returned as it is. */
Program *program_merge(Arena *a, Program **files, int count);

/* Whether `d` declares a function: a `let` (not `let mut`) bound to a lambda
 * literal. A `let mut` bound to one is a variable holding a function value,
 * like any `let mut`: it may be reassigned, and a call goes through its
 * current value. */
bool decl_is_function(const Decl *d);

/* Whether `d` declares a variable: a `let` or `let mut` that is not a
 * function declaration (decl_is_function). A name bound to one holds a value;
 * a function or extern it names is code. */
bool decl_is_variable(const Decl *d);

/* Whether `d` is a `let` the compiler initializes: one outside any function,
 * at the top level or in a module, other than a binding entered at an
 * interactive session's prompt (whose initializer runs when it is entered).
 * Its initializer is a constant expression, and its value is static data. */
bool decl_is_static(const Decl *d);

/* Whether `d` is a template: a struct, union or function with type parameters,
 * of which only the instances are emitted. */
bool decl_is_generic(const Decl *d);

/* Whether `d` is the program's entry point, a file-scope `let main`. A module
 * member spelled `main` is an ordinary function. */
bool decl_is_entry_point(const Decl *d);

/* Whether `name` is `_`, which binds nothing wherever a name is bound (a
 * `let`, a parameter, a loop variable), as it does in a pattern: no binding
 * named `_` can be read, and a top-level `let _` declares nothing. */
bool is_wildcard_name(const char *name);

/* Whether `d` is a top-level or module `let _`: it is checked, and its
 * initializer folded, as any constant's is, but it declares no symbol. */
bool decl_binds_nothing(const Decl *d);

