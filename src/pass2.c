#include "builtin.h"
#include "pass2.h"
#include "diag.h"
#include "facts.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

/* ---- Scope for local bindings ---- */

typedef struct {
    const char *name;
    const char *codegen_name;   /* unique C name for shadowing */
    Type *type;
    bool is_mut;
    Provenance prov;            /* provenance of the bound value */
    Provenance elem_prov;       /* provenance of the values it holds (see Expr.elem_prov) */
    SrcLoc def_loc;             /* source loc where this name is introduced (editor
                                   go-to-def on a block-local); {0} if synthesized */
    bool is_param;              /* a function parameter; the LSP hovers it as
                                   name: type with no doc-comment scan */
    Expr *lambda_init;          /* the EXPR_FUNC this (immutable) binding was initialized
                                   with, else NULL; lets alloc(f) see the context
                                   layout through the binding */
    Expr *static_fn;            /* an immutable binding to a static function
                                   (fn_static_target): the expression naming it */
    Expr *named_fn;             /* the function this name declares (a `let` of a lambda),
                                   whose parameter defaults a call by the name may use */
    int decl_level;             /* loop depth (within its function) of the scope
                                   that declared it */
    uint8_t kind;               /* BindingKind */
} LocalBinding;

typedef struct Scope Scope;
struct Scope {
    Scope *parent;
    Arena *arena;            /* owns the locals array (grown arena-side, freed with the AST) */
    LocalBinding *locals;
    int local_count;
    int local_cap;
    bool is_lambda_boundary;
    bool is_loop_body;       /* with is_lambda_boundary: the body of a loop over a
                                sequence, a function only to the backends */
    bool is_global;          /* root scope; bindings here are not captures */
    int loop_level;          /* loop bodies enclosing this scope within its
                                function: a loop body's scope is one deeper than
                                the scope around the loop; a function body is 0 */
};

typedef struct LambdaCtx LambdaCtx;
struct LambdaCtx {
    LambdaCtx *parent;
    Capture *entries;
    int count;
    int cap;
    /* Return statements collected during this function's body check, so they can
       be validated against the inferred return type once the body's tail type is
       known. A nested EXPR_FUNC pushes its own ctx, so each return goes to its
       innermost lambda. */
    struct Expr **returns;
    int return_count;
    int return_cap;
    /* x? propagation sites collected during this function's body check.
       Once the return type is inferred, each site is validated against it
       (result-prop needs a result, option-prop an option; see EXPR_FUNC)
       and stamped with the resolved type for codegen. */
    struct Expr **props;
    int prop_count;
    int prop_cap;
    /* Self-recursion: when this lambda is the init of a `let f = <lambda>` binding,
       self_name/self_codegen_name identify the binding visible within the body, and
       self_referenced records whether it was actually used (gates codegen of the
       materialized self fat pointer so unused locals don't trip -Werror). */
    const char *self_name;
    const char *self_codegen_name;
    bool self_referenced;
    /* Sequences (see there). `elem` is what a sequence function yields. The body
       of a loop over a sequence is a function of its own to the backends, but
       its returns and propagations are its owner's. */
    Expr *fn;
    bool is_top;                 /* a declaration's function; one checked where another
                                    needs its type has that one as its parent */
    bool calls_self;             /* it calls itself by name (mark_self_tail) */
    bool is_seq;
    bool for_body;
    bool in_loop;                /* made in a loop's body, for the message on its break */
    Type *elem;
    Type *exit_type;             /* the return type, for the loops over sequences that
                                    leave the function; one cell, settled at the end */
    struct SeqPatch { struct SeqPatch *next; struct Expr *node, *ret; }
        *seq_exits,              /* the `result` let and the return of each such loop */
        *seq_fails;              /* the failure each x? in one returns */
    bool left_used, result_used; /* what the loop being checked needs of `left` and `result` */
};

static Scope *scope_new(Arena *a, Scope *parent) {
    Scope *s = arena_alloc(a, sizeof(Scope));
    s->parent = parent;
    s->arena = a;
    s->loop_level = parent ? parent->loop_level : 0;
    return s;
}

/* Give `e` the poison type and return it. Later checks accept the poison type
 * silently, so one error does not cascade into more. */
static Type *poison(Expr *e) {
    e->type = type_error();
    return e->type;
}

static int local_id_counter = 0;

/* Mint the C name for a function-local binding of any form: `let`, parameter,
 * for-loop variable, or pattern binding.
 *
 * `_l_<name>_<id>` does three jobs. The id makes shadowing work. The `_l_`
 * prefix keeps the name out of the file-scope namespaces the emitted body
 * relies on (libc's `abort`/`snprintf`, the `fc_*` runtime, the `fc__*` user
 * namespace), so no list of borrowed symbols has to be maintained. And because
 * every binding is rewritten, a source name that spells a codegen temporary
 * (`_subj0`, `_sg0_0`, `_fe0`, `_match1`, `_l_x_0`) becomes `_l__subj0_7` and
 * cannot collide with it. It also makes a C-keyword escape unnecessary:
 * `_l_int_3` is not a keyword. The space that begins a name pass2 made up
 * itself (SEQ_CONSUMER and the rest) is left out. */
static const char *local_c_name(Arena *a, const char *name) {
    if (name[0] == ' ') name++;
    return arena_sprintf(a, "_l_%s_%d", name, local_id_counter++);
}

/* Add a binding to scope `s` and return it, with unknown provenance. The
 * pointer is valid until the next scope_add on `s`. */
static LocalBinding *scope_add(Scope *s, const char *name, const char *codegen_name,
                               Type *type, bool is_mut, SrcLoc def_loc) {
    /* Grow arena-side so the locals array is reclaimed with the AST arena
     * (a long-running server frees it; the CLI frees it at the end). */
    if (s->local_count >= s->local_cap) {
        int nc = s->local_cap ? s->local_cap * 2 : 8;
        LocalBinding *nl = arena_alloc(s->arena, sizeof(LocalBinding) * (size_t)nc);
        if (s->local_count)
            memcpy(nl, s->locals, sizeof(LocalBinding) * (size_t)s->local_count);
        s->locals = nl;
        s->local_cap = nc;
    }
    LocalBinding *b = &s->locals[s->local_count++];
    *b = (LocalBinding){ .name = name, .codegen_name = codegen_name, .type = type,
                         .is_mut = is_mut, .prov = PROV_UNKNOWN,
                         .elem_prov = PROV_UNKNOWN, .def_loc = def_loc,
                         .decl_level = s->loop_level, .kind = BIND_LET };
    return b;
}

/* The nearest binding of `name`. With `module_only` the search ends after the
 * current module's global scope, as name resolution does: a parent module's
 * bindings are reached through resolve_name instead. */
static LocalBinding *scope_find(Scope *s, const char *name, bool module_only) {
    for (Scope *sc = s; sc; sc = sc->parent) {
        for (int i = sc->local_count - 1; i >= 0; i--)
            if (sc->locals[i].name == name)
                return &sc->locals[i];
        if (module_only && sc->is_global) break;
    }
    return NULL;
}

/* Scope lookup with lambda boundary crossing and mutability tracking.
   Boundary crossings are counted when moving from a boundary scope to its parent,
   so bindings within the boundary scope itself are not treated as captures.
   Stops at the first is_global scope (the current module boundary); parent
   module bindings are resolved by resolve_name's interleaved parent/import
   walk. */
static Type *scope_lookup_capture(Scope *s, const char *name,
    const char **out_codegen_name, bool *out_is_mut, int *out_crossings,
    bool *out_is_global, SrcLoc *out_def_loc, bool *out_is_param)
{
    int crossings = 0;
    for (Scope *sc = s; sc; sc = sc->parent) {
        for (int i = sc->local_count - 1; i >= 0; i--) {
            if (sc->locals[i].name == name) {
                if (out_codegen_name) *out_codegen_name = sc->locals[i].codegen_name;
                if (out_is_mut) *out_is_mut = sc->locals[i].is_mut;
                /* Global scope bindings are never captures */
                if (out_crossings) *out_crossings = sc->is_global ? 0 : crossings;
                if (out_is_global) *out_is_global = sc->is_global;
                if (out_def_loc) *out_def_loc = sc->locals[i].def_loc;
                if (out_is_param) *out_is_param = sc->locals[i].is_param;
                return sc->locals[i].type;
            }
        }
        /* Stop after the current module's global scope. The interleaved
         * resolution loop handles parent members and imports in order. */
        if (sc->is_global) break;
        /* Count boundary when leaving this scope to search parent */
        if (sc->is_lambda_boundary) crossings++;
    }
    if (out_codegen_name) *out_codegen_name = NULL;
    if (out_is_mut) *out_is_mut = false;
    if (out_crossings) *out_crossings = 0;
    if (out_is_global) *out_is_global = false;
    if (out_def_loc) *out_def_loc = (SrcLoc){0};
    if (out_is_param) *out_is_param = false;
    return NULL;
}

/* Whether the binding scope_lookup_capture found for `name` is one of the
 * function being checked, reached through nothing but loops over sequences. */
static bool captured_by_loops_only(Scope *s, const char *name) {
    for (Scope *sc = s; sc; sc = sc->parent) {
        for (int i = sc->local_count - 1; i >= 0; i--)
            if (sc->locals[i].name == name) return true;
        if (sc->is_global || (sc->is_lambda_boundary && !sc->is_loop_body)) return false;
    }
    return false;
}

/* The loop level of what lasts as long as the innermost function's call: its
 * own copies of what it captured, and alloca. In the body of a loop over a
 * sequence that is one iteration. */
static int captured_copy_level(Scope *s) {
    while (s && !s->is_lambda_boundary) s = s->parent;
    return s && s->is_loop_body ? s->loop_level : 0;
}

/* The lambda literal an immutable local binding was initialized with, NULL if
 * the name is unbound, mutable, or not bound directly to a lambda. Crosses
 * lambda boundaries: alloc(f) in a nested lambda that captured f still sees
 * f's context layout. */
static Expr *scope_lookup_lambda_init(Scope *s, const char *name) {
    LocalBinding *b = scope_find(s, name, true);
    return b && !b->is_mut ? b->lambda_init : NULL;
}

/* The static function an immutable local binding stands for (its
 * static_fn), NULL if the name is unbound, mutable, or bound to a function
 * known only at run time. Crosses lambda boundaries: the function is the same
 * code wherever the name is read. */
static Expr *scope_lookup_static_fn(Scope *s, const char *name) {
    LocalBinding *b = scope_find(s, name, true);
    return b && !b->is_mut ? b->static_fn : NULL;
}

static Provenance scope_lookup_prov(Scope *s, const char *name) {
    LocalBinding *b = scope_find(s, name, false);
    return b ? b->prov : PROV_UNKNOWN;
}

/* The provenance of the values a binding holds (see Expr.elem_prov). */
static Provenance scope_lookup_elem_prov(Scope *s, const char *name) {
    LocalBinding *b = scope_find(s, name, false);
    return b ? b->elem_prov : PROV_UNKNOWN;
}

/* ---- Provenance tags ---- */

enum {
    PROV_FRESH_LEVEL = 1 << 16,     /* the loop level of an element in its sequence's own
                                     * frame, until the loop that receives it is known */
    ENCLOSING_LEVELS = 1 << 12,     /* of loops, in each function around a closure */
};

/* The sets that tags name (PROV_GIVEN), of bits for the things a function is given:
 * its parameters, then two for each variable a closure captured, what the variable has
 * and the variable itself, as a pointer to it. Thing i has bit 4i for what it points into,
 * and bit 4i + 1 for what is reached through that: the elements of a slice or sequence,
 * the pointers in a struct behind a pointer. Bits 4i + 2 and 4i + 3 are the same two for
 * what it returned, if it is a function. A captured variable is known where the closure
 * is made, so its tags carry that too: `known`, never the closure's own stack.
 *
 * Each set is kept once, so equal sets have equal tags, and for as long as the process
 * runs: a set says nothing about the program it came from. */
typedef struct {
    uint64_t *words;        /* the last is not 0 */
    int count;
    Provenance known;
} GivenSet;

static GivenSet *given_sets;
static int given_set_count, given_set_cap;

static bool prov_is_given(Provenance p) { return p >= PROV_GIVEN; }

/* What is known of a tag besides the set. */
static Provenance prov_known(Provenance p) {
    return prov_is_given(p) ? given_sets[p - PROV_GIVEN].known : p;
}

/* Stack storage of the function being checked. */
static bool prov_is_own_stack(Provenance p) { return p >= PROV_STACK && p < PROV_ENCLOSING; }

/* Stack storage of a function around the closure being checked. */
static bool prov_is_enclosing(Provenance p) { return prov_known(p) >= PROV_ENCLOSING; }

static bool prov_is_stack(Provenance p) { return prov_known(p) >= PROV_STACK; }

/* Memory alloc made, from the heap or an allocator. */
static bool prov_is_alloc(Provenance p) {
    p = prov_known(p);
    return p == PROV_HEAP || p == PROV_ALLOCATOR || p == PROV_ALLOC;
}

/* The loop depth a stack value's storage is reused at (0: the whole call). */
static int prov_loop_level(Provenance p) {
    return prov_is_own_stack(p) ? (int)(p - PROV_STACK) : 0;
}

static Provenance prov_stack_at(int loop_level) {
    return (Provenance)(PROV_STACK + (loop_level > 0 ? loop_level : 0));
}

/* What a closure sees as the stack storage of a function around it that has `depth` more
 * around itself, good for loop `level` there. */
static Provenance prov_enclosing_at(int depth, int level) {
    const int depths = (PROV_GIVEN - PROV_ENCLOSING) / ENCLOSING_LEVELS;
    if (depth >= depths) depth = depths - 1;
    if (level >= ENCLOSING_LEVELS) level = ENCLOSING_LEVELS - 1;
    return (Provenance)(PROV_ENCLOSING + depth * ENCLOSING_LEVELS + level);
}

/* An order on how soon memory is gone, for what is on the stack. Anything else counts
 * as lasting for the whole call. */
static int prov_rank(Provenance p) {
    return prov_is_enclosing(p) ? (int)(prov_known(p) - PROV_GIVEN) : prov_loop_level(p);
}

/* Whether two tags of stack storage are of the same function's. */
static bool prov_same_frame(Provenance p, Provenance q) {
    if (!prov_is_enclosing(p) || !prov_is_enclosing(q)) return !prov_is_enclosing(p);
    return (prov_known(p) - PROV_ENCLOSING) / ENCLOSING_LEVELS ==
           (prov_known(q) - PROV_ENCLOSING) / ENCLOSING_LEVELS;
}

/* The tag of the set in `words`, which this takes over. */
static Provenance given_set_tag(uint64_t *words, int count, Provenance known) {
    while (count > 0 && !words[count - 1]) count--;
    size_t size = sizeof *words * (size_t)count;
    for (int i = 0; i < given_set_count; i++)
        if (given_sets[i].count == count && given_sets[i].known == known &&
            memcmp(given_sets[i].words, words, size) == 0) {
            free(words);
            return (Provenance)(PROV_GIVEN + i);
        }
    GivenSet set = { words, count, known };
    DA_APPEND(given_sets, given_set_count, given_set_cap, set);
    return (Provenance)(PROV_GIVEN + given_set_count - 1);
}

/* The set of one bit. */
static Provenance given_bit(int bit, Provenance known) {
    int count = bit / 64 + 1;
    uint64_t *words = xcalloc((size_t)count, sizeof *words);
    words[bit / 64] = (uint64_t)1 << (bit % 64);
    return given_set_tag(words, count, known);
}

/* One past the last bit that the set of `p` may have: 0 for a tag without one. */
static int given_bits(Provenance p) {
    return prov_is_given(p) ? 64 * given_sets[p - PROV_GIVEN].count : 0;
}

static bool prov_has(Provenance p, int bit) {
    return bit < given_bits(p) &&
           (given_sets[p - PROV_GIVEN].words[bit / 64] >> (bit % 64) & 1);
}

/* The tag `p` with something else known of it. */
static Provenance prov_with_known(Provenance p, Provenance known) {
    if (!prov_is_given(p)) return known;
    GivenSet s = given_sets[p - PROV_GIVEN];
    uint64_t *words = xmalloc((size_t)s.count * sizeof *words);
    memcpy(words, s.words, (size_t)s.count * sizeof *words);
    return given_set_tag(words, s.count, known);
}

/* Conservative merge: if any branch is stack, the result is stack, as soon gone as the
 * sooner gone of the two. What may be the function's own stack is that, whatever else
 * it may be: no memory that outlives the call can keep it. */
static Provenance merge_prov(Provenance a, Provenance b) {
    if (a == b) return a;
    Provenance x = prov_known(a), y = prov_known(b), known;
    if (!prov_is_stack(x) && !prov_is_stack(y))
        known = x == y ? x : prov_is_alloc(x) && prov_is_alloc(y) ? PROV_ALLOC : PROV_UNKNOWN;
    else if (prov_is_stack(x) && prov_is_stack(y))
        known = prov_rank(x) > prov_rank(y) ? x : y;
    else
        known = prov_is_stack(x) ? x : y;
    if (prov_is_own_stack(known)) return known;
    if (!prov_is_given(a)) return prov_with_known(b, known);
    if (!prov_is_given(b)) return prov_with_known(a, known);
    GivenSet s = given_sets[a - PROV_GIVEN], t = given_sets[b - PROV_GIVEN];
    int count = s.count > t.count ? s.count : t.count;
    uint64_t *words = xcalloc((size_t)count, sizeof *words);
    for (int i = 0; i < count; i++)
        words[i] = (i < s.count ? s.words[i] : 0) | (i < t.count ? t.words[i] : 0);
    return given_set_tag(words, count, known);
}

/* The tag of a pointer loaded from storage tagged `p`. Memory that alloc made
 * may hold pointers from any other alloc, so which one is not known. */
static Provenance prov_loaded(Provenance p) {
    return prov_is_alloc(p) ? prov_with_known(p, PROV_ALLOC) : p;
}

/* The tag of a pointer loaded through one tagged `p`. */
static Provenance prov_through(Provenance p) {
    if (!prov_is_given(p)) return prov_loaded(p);
    const uint64_t points = 0x5555555555555555u;
    GivenSet from = given_sets[p - PROV_GIVEN];
    uint64_t *words = xcalloc((size_t)from.count, sizeof *words);
    for (int i = 0; i < from.count; i++)
        words[i] = (from.words[i] & points) << 1 | (from.words[i] & ~points);
    return given_set_tag(words, from.count, prov_loaded(from.known));
}

/* Whether memory so tagged was there before the call: reached through a parameter or a
 * captured variable, and not only through what a function value returned, which may be
 * anywhere. */
static bool prov_is_older(Provenance p) {
    for (int i = 0; i < given_bits(p) / 64; i++)
        if (given_sets[p - PROV_GIVEN].words[i] & 0x3333333333333333u) return true;
    return false;
}

/* Whether a value so tagged is followed: into a frame, or something given. */
static bool prov_is_followed(Provenance p) { return prov_is_stack(p) || prov_is_given(p); }

/* A node that passes a value through unchanged (an unwrap, a cast, a block, a
 * view of the same buffer) takes both of its provenance tags: where the value
 * lives and what it holds. Copying only `prov` loses the taint on the held
 * values. */
static void inherit_prov(Expr *e, const Expr *from) {
    e->prov = from->prov;
    e->elem_prov = from->elem_prov;
}

/* Both provenance tags of a value, carried where there is no Expr to hold
 * them: a loop's joined break values, or the value a pattern destructures. */
typedef struct {
    Provenance prov;
    Provenance elem_prov;
} ProvPair;

static const ProvPair PROV_PAIR_UNKNOWN = { PROV_UNKNOWN, PROV_UNKNOWN };

static ProvPair prov_of(const Expr *e) {
    return (ProvPair){ e->prov, e->elem_prov };
}

/* Join one more producer (a loop's `break v`) into an accumulated pair. */
static void prov_pair_join(ProvPair *j, const Expr *v) {
    j->prov = merge_prov(j->prov, v->prov);
    j->elem_prov = merge_prov(j->elem_prov, v->elem_prov);
}

/* A local variable, to the code of `scope`. */
typedef struct {
    LocalBinding *b;        /* NULL: not in scope */
    bool captured;          /* it is of a function around the one being checked */
    int depth;              /* and that function has so many around it */
} Variable;

/* The variable with the unique name `name`. */
static Variable find_variable(Scope *scope, const char *name) {
    Variable v = {0};
    for (Scope *s = scope; s; s = s->parent) {
        for (int i = s->local_count - 1; i >= 0 && !v.b; i--)
            if (s->locals[i].codegen_name == name) v.b = &s->locals[i];
        if (!s->is_lambda_boundary || s->is_loop_body) continue;
        if (v.b) v.depth++;
        else v.captured = true;
    }
    return v;
}

/* Unify two if-branch / match-arm result types. A `never` (return/break/continue)
   branch carries no value, so the result is the other branch's type. When both
   diverge, the result is `never`. Returns the unified type, or NULL if the two
   concrete types are incompatible (the caller emits the "different types"
   diagnostic). */
static Type *unify_branch(Type *a, Type *b) {
    /* A branch whose type is not known yet (a recursive call, while the function's
       type is being inferred) says nothing about it, so the other one decides. */
    if (type_is_unresolved(a)) return b;
    if (type_is_unresolved(b)) return a;
    if (type_is_never(a)) return b;
    if (type_is_never(b)) return a;
    if (type_eq(a, b)) return a;
    return NULL;
}

/* Does this type carry provenance (pointer-like, slice-like, or closure-like)?
 * A struct/union carries provenance if any of its fields/variants does, so a
 * stack-allocated struct with a stack-pointer field is rejected at the same
 * return/escape sites as a bare stack pointer. */
static bool type_has_provenance(Type *t) {
    diag_stack_check_here();
    if (!t) return false;
    if (t->kind == TYPE_POINTER || t->kind == TYPE_SLICE ||
        t->kind == TYPE_ANY_PTR) return true;
    /* A fixed array holds its elements inline, so it carries what they do. */
    if (t->kind == TYPE_FIXED_ARRAY) return type_has_provenance(t->fixed_array.elem);
    /* Capturing closures have a stack-allocated context struct */
    if (t->kind == TYPE_FUNC) return true;
    /* Option/result wrapping a pointer/slice also carries provenance */
    if (t->kind == TYPE_OPTION) return type_has_provenance(t->option.inner);
    if (t->kind == TYPE_RESULT) return type_has_provenance(t->result.inner);
    if (t->kind == TYPE_STRUCT) {
        for (int i = 0; i < t->struc.field_count; i++) {
            if (type_has_provenance(t->struc.fields[i].type)) return true;
        }
        return false;
    }
    if (t->kind == TYPE_UNION) {
        for (int i = 0; i < t->unio.variant_count; i++) {
            if (t->unio.variants[i].payload &&
                type_has_provenance(t->unio.variants[i].payload)) return true;
        }
        return false;
    }
    /* Conservative: unresolved stubs might refer to a struct with pointer fields,
     * and a type variable may stand for any type */
    if (t->kind == TYPE_STUB || t->kind == TYPE_TYPE_VAR) return true;
    return false;
}

/* The provenance a struct literal's field initializer `value` gives the
 * struct, for a field of type `field_type`; false when it gives none. A
 * fixed-array field holds a copy of the value's elements, so the struct holds
 * what they point to (the value's elem_prov) inline, not the value's own
 * storage. Any other field holds the value itself (its prov) and, one level
 * down, what the value holds (its elem_prov). `*carrier` is the type that
 * carries it, for messages. */
static bool field_init_prov(Type *field_type, const Expr *value, ProvPair *out,
                            Type **carrier) {
    if (field_type && field_type->kind == TYPE_FIXED_ARRAY) {
        Type *vt = value->type;
        Type *elem = vt && vt->kind == TYPE_SLICE ? vt->slice.elem : NULL;
        if (!type_has_provenance(elem)) return false;
        *out = (ProvPair){ value->elem_prov, PROV_UNKNOWN };
        *carrier = elem;
        return true;
    }
    if (!type_has_provenance(value->type)) return false;
    *out = prov_of(value);
    *carrier = value->type;
    return true;
}

/* The declared type of field `name` of struct type `st`, or NULL. */
static Type *struct_field_type(Type *st, const char *name) {
    const StructField *f = type_struct_field(st, name);
    return f ? f->type : NULL;
}

static Type *seq_elem(const Type *t);

/* Whether a value of type `t` can hold pointers one level down, in what it
 * points at. */
static bool type_holds_provenance(Type *t) {
    if (!t) return false;
    if (t->kind == TYPE_SLICE) return type_has_provenance(t->slice.elem);
    if (t->kind == TYPE_POINTER) return type_has_provenance(t->pointer.pointee);
    if (t->kind == TYPE_OPTION) return type_holds_provenance(t->option.inner);
    if (t->kind == TYPE_RESULT) return type_holds_provenance(t->result.inner);
    return t->kind != TYPE_ANY_PTR && type_has_provenance(t);
}

/* Add what `p` says the function was given to `*set`. */
static void note_flow(Provenance *set, Provenance p) {
    if (prov_is_given(p)) *set = merge_prov(*set, p);
}

struct CheckCtx;
static FnFlow *flow_of(struct CheckCtx *ctx, Expr *fn);

/* What thing `i` of those a function was given points into, or what is reached through
 * that. */
static Provenance prov_item(int i, bool held) { return given_bit(4 * i + held, PROV_UNKNOWN); }

/* What thing `i`, a function, returned, or what that holds. */
static Provenance prov_returned(int i, bool held) {
    return given_bit(4 * i + 2 + held, PROV_UNKNOWN);
}

/* An element in its sequence's own frame, or what holds one: good for one
 * iteration of the loop that receives it. */
static bool prov_is_fresh(Provenance p) { return prov_loop_level(p) == PROV_FRESH_LEVEL; }

/* A value returned from `fn` must not point into its frame. */
static void check_returned_value(struct CheckCtx *ctx, Expr *fn, Expr *value, SrcLoc loc) {
    if (!type_has_provenance(value->type)) return;
    if (fn && (prov_is_given(value->prov) || prov_is_given(value->elem_prov))) {
        FnFlow *flow = flow_of(ctx, fn);
        note_flow(&flow->result, value->prov);
        note_flow(&flow->result_held, value->elem_prov);
    }
    if (!prov_is_stack(value->prov)) {
        if (prov_is_own_stack(value->elem_prov) && type_holds_provenance(value->type))
            diag_error(loc, "cannot return this %s from function: it holds pointers to "
                "stack-allocated memory", type_name(value->type));
        return;
    }
    if (value->type->kind == TYPE_FUNC)
        diag_error(loc, "cannot return a capturing closure");
    else if (seq_elem(value->type))
        diag_error(loc, "cannot return a sequence, which holds its arguments in the frame of the "
            "function that made it; 'yield_all' it instead, which makes this a sequence function");
    else
        diag_error(loc, "cannot return stack-allocated %s from function",
                   type_name(value->type));
}

/* ---- Loop-carried escape pre-taint ----
 * Escape analysis is flow-insensitive and runs in a single textual pass, so a
 * read of a `let mut` binding that comes textually before its stack-tainting
 * reassignment is checked while the binding still looks safe, yet in a loop
 * that read runs after the assignment on a later iteration:
 *     let mut p = ...
 *     for _ in 0..2
 *         saved = p      // iteration 2 observes &x from iteration 1
 *         let mut x = 5
 *         p = &x
 * So before a loop body is checked, any in-scope mut binding that is assigned a
 * (transitively) stack-derived value anywhere in the body is marked PROV_STACK
 * up front, and every read inside and after the loop sees it. The taint is
 * monotone (never cleared), so this can only add rejections. */

/* A set of interned names (compared by pointer). */
typedef struct {
    const char **names;
    int count;
    int cap;
} NameSet;

static bool name_set_has(const NameSet *set, const char *name) {
    for (int i = 0; i < set->count; i++)
        if (set->names[i] == name) return true;
    return false;
}

/* Add a name; returns whether it was new. */
static bool name_set_add(NameSet *set, const char *name) {
    if (name_set_has(set, name)) return false;
    DA_APPEND(set->names, set->count, set->cap, name);
    return true;
}

/* One pre-taint pass state. The loop body has not been checked yet, so its own
 * bindings are in no scope. `body_names` collects every name the body binds
 * (by a let, a destructuring let, or a match or for pattern), and
 * `stack_names` those bound or assigned a may-be-stack value. Both are
 * flow-insensitive: a name bound twice counts as stack if either binding is. */
typedef struct {
    struct CheckCtx *ctx;   /* to resolve field types (path_type) */
    Scope *scope;
    NameSet body_names;
    NameSet stack_names;
    bool changed;   /* a binding or name newly became stack-tainted this sweep */
} Pretaint;

static bool pretaint_has_name(const Pretaint *pt, const char *name) {
    return name_set_has(&pt->stack_names, name);
}

static void pretaint_add_name(Pretaint *pt, const char *name) {
    if (name_set_add(&pt->stack_names, name)) pt->changed = true;
}

static bool expr_may_yield_stack(const Pretaint *pt, Expr *e);
static Type *resolve_type(struct CheckCtx *ctx, Type *t);

/* The type of a path of fields, elements and dereferences from a binding in
 * scope, or NULL when it is not known before the body is checked: the root is
 * a name the body binds, or not a binding at all. An inline array has its
 * TYPE_FIXED_ARRAY here, not the slice that reading it gives. */
static Type *path_type(const Pretaint *pt, Expr *e) {
    Type *t = NULL;
    switch (e->kind) {
    case EXPR_IDENT:
        if (name_set_has(&pt->body_names, e->ident.name)) return NULL;
        t = scope_lookup_capture(pt->scope, e->ident.name, NULL, NULL, NULL, NULL, NULL, NULL);
        break;
    case EXPR_FIELD: case EXPR_DEREF_FIELD:
        t = path_type(pt, e->field.object);
        if (t && t->kind == TYPE_POINTER) t = resolve_type(pt->ctx, t->pointer.pointee);
        t = struct_field_type(t, e->field.name);
        break;
    case EXPR_INDEX:
        t = path_type(pt, e->index.object);
        if (!t) return NULL;
        if (t->kind == TYPE_SLICE) t = t->slice.elem;
        else if (t->kind == TYPE_POINTER) t = t->pointer.pointee;
        else if (t->kind == TYPE_FIXED_ARRAY) t = t->fixed_array.elem;
        else if (t->kind == TYPE_STRUCT && t->struc.is_tuple &&
                 e->index.index->kind == EXPR_INT_LIT &&
                 e->index.index->int_lit.value < (uint64_t)t->struc.field_count)
            t = t->struc.fields[e->index.index->int_lit.value].type;
        else return NULL;
        break;
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op != TOK_STAR) return NULL;
        t = path_type(pt, e->unary_prefix.operand);
        t = t && t->kind == TYPE_POINTER ? t->pointer.pointee : NULL;
        break;
    default:
        return NULL;
    }
    return t ? resolve_type(pt->ctx, t) : NULL;
}

/* Is `e` a path whose type is known to hold no pointer, such as a number read
 * out of a stack buffer? An inline array is not: reading it gives a view. */
static bool path_is_plain_data(const Pretaint *pt, Expr *e) {
    Type *t = path_type(pt, e);
    return t && t->kind != TYPE_FIXED_ARRAY && !type_has_provenance(t);
}

/* Could the values held by `e` (its elements) be stack-derived? Tracked one
 * level deep, as Expr.elem_prov is. */
static bool elems_may_yield_stack(const Pretaint *pt, Expr *e) {
    if (e->kind == EXPR_IDENT)
        return pretaint_has_name(pt, e->ident.name) ||
               prov_is_stack(scope_lookup_prov(pt->scope, e->ident.name)) ||
               prov_is_stack(scope_lookup_elem_prov(pt->scope, e->ident.name));
    if (e->kind == EXPR_ARRAY_LIT) {
        for (int i = 0; i < e->array_lit.elem_count; i++)
            if (expr_may_yield_stack(pt, e->array_lit.elems[i])) return true;
        return false;
    }
    /* A view holds what its pointer points to, and xs.ptr what xs does. */
    if (e->kind == EXPR_SLICE_LIT) return elems_may_yield_stack(pt, e->slice_lit.ptr_expr);
    if (e->kind == EXPR_CAST) return elems_may_yield_stack(pt, e->cast.operand);
    if ((e->kind == EXPR_FIELD || e->kind == EXPR_DEREF_FIELD) &&
        strcmp(e->field.name, "ptr") == 0)
        return elems_may_yield_stack(pt, e->field.object);
    return expr_may_yield_stack(pt, e);
}

typedef struct {
    const Pretaint *pt;
    bool found;
} PretaintSearch;

/* A `break v` of the loop being judged whose value may be stack-derived.
 * Breaks inside a nested loop belong to that loop, and a lambda's body is a
 * separate function. */
static void find_stack_break(Expr *e, void *search) {
    PretaintSearch *ps = search;
    if (ps->found || e->kind == EXPR_FUNC || e->kind == EXPR_LOOP || e->kind == EXPR_FOR)
        return;
    if (e->kind == EXPR_BREAK && e->break_expr.value &&
        expr_may_yield_stack(ps->pt, e->break_expr.value)) {
        ps->found = true;
        return;
    }
    expr_for_each_child(e, find_stack_break, search);
}

/* A name used inside a lambda that is a local of the enclosing function (or a
 * name the loop body binds), so the lambda may capture it. Over-approximate: a
 * lambda parameter that shadows the local still counts. */
static void find_local_use(Expr *e, void *search) {
    PretaintSearch *ps = search;
    if (ps->found) return;
    if (e->kind == EXPR_IDENT) {
        bool is_global = false;
        if (name_set_has(&ps->pt->body_names, e->ident.name) ||
            (scope_lookup_capture(ps->pt->scope, e->ident.name, NULL, NULL, NULL,
                                  &is_global, NULL, NULL) && !is_global)) {
            ps->found = true;
            return;
        }
    }
    expr_for_each_child(e, find_local_use, search);
}

static bool expr_may_yield_stack(const Pretaint *pt, Expr *e);

/* Could the storage lvalue `lv` names be on the stack? A binding declared at
 * global scope is not; a field or element reached through a pointer or slice
 * binding lives where that binding points; anything else is assumed to be. A
 * name the loop body binds is the body's local, whatever an outer scope holds
 * under it. */
static bool lvalue_may_be_stack(const Pretaint *pt, Expr *lv) {
    switch (lv->kind) {
    case EXPR_IDENT: {
        if (name_set_has(&pt->body_names, lv->ident.name)) return true;
        bool global = false;
        Type *t = scope_lookup_capture(pt->scope, lv->ident.name, NULL, NULL, NULL,
                                       &global, NULL, NULL);
        return !(t && global);
    }
    case EXPR_FIELD: case EXPR_DEREF_FIELD: case EXPR_INDEX: {
        Expr *o = lv->kind == EXPR_INDEX ? lv->index.object : lv->field.object;
        if (o->kind != EXPR_IDENT || name_set_has(&pt->body_names, o->ident.name)) return true;
        Type *t = scope_lookup_capture(pt->scope, o->ident.name, NULL, NULL, NULL,
                                       NULL, NULL, NULL);
        if (!t) return true;
        if (t->kind == TYPE_POINTER || t->kind == TYPE_SLICE) return expr_may_yield_stack(pt, o);
        return lvalue_may_be_stack(pt, o);
    }
    case EXPR_UNARY_PREFIX:
        if (lv->unary_prefix.op == TOK_STAR)
            return expr_may_yield_stack(pt, lv->unary_prefix.operand);
        return true;
    default:
        return true;
    }
}

/* Could the cell an atomic reaches through `p` hold a stack address? Only a
 * cell on the stack can: an atomic write, like an assignment, never puts a
 * stack address in heap or static memory. */
static bool atomic_cell_may_hold_stack(const Pretaint *pt, Expr *p) {
    if (p->kind == EXPR_UNARY_PREFIX && p->unary_prefix.op == TOK_AMP)
        return lvalue_may_be_stack(pt, p->unary_prefix.operand);
    return expr_may_yield_stack(pt, p);
}

/* Could evaluating `e` produce a value with stack provenance? A syntactic
 * over-approximation, used only by the pre-taint, so it must not depend on
 * type information pass2 has not computed yet. Every kind is listed, so a new
 * one has to be classified here. */
static bool expr_may_yield_stack(const Pretaint *pt, Expr *e) {
    if (!e) return false;
    PretaintSearch search = { pt, false };
    switch (e->kind) {
    /* Stack-backed temporaries. */
    case EXPR_ARRAY_LIT:
        return !e->array_lit.is_const;   /* a `const` one is static data */
    case EXPR_INTERP_STRING:
        return true;
    case EXPR_ALLOC:
        return e->alloc_expr.is_stack;   /* alloca; alloc is heap */
    case EXPR_CAST:
        /* A cast keeps the operand's provenance. */
        return expr_may_yield_stack(pt, e->cast.operand);

    case EXPR_IDENT:
        return pretaint_has_name(pt, e->ident.name) ||
               prov_is_stack(scope_lookup_prov(pt->scope, e->ident.name));
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op == TOK_AMP) {
            /* An address lives where its operand does. A static function's
             * is a constant, wherever the function is declared. */
            Expr *operand = e->unary_prefix.operand;
            return !(operand->kind == EXPR_IDENT &&
                     scope_lookup_static_fn(pt->scope, operand->ident.name)) &&
                   lvalue_may_be_stack(pt, operand);
        }
        if (e->unary_prefix.op == TOK_STAR)
            return !path_is_plain_data(pt, e) &&
                   expr_may_yield_stack(pt, e->unary_prefix.operand);
        return false;
    case EXPR_ATOMIC_LOAD:
        return atomic_cell_may_hold_stack(pt, e->atomic_load.ptr);
    case EXPR_ATOMIC_RMW:       /* yields the cell's old value, as a load does */
        return atomic_cell_may_hold_stack(pt, e->atomic_rmw.ptr);
    case EXPR_BINARY:
        /* Pointer arithmetic stays in its operand's buffer. */
        if (e->binary.op == TOK_PLUS || e->binary.op == TOK_MINUS)
            return expr_may_yield_stack(pt, e->binary.left) ||
                   expr_may_yield_stack(pt, e->binary.right);
        return false;

    /* Pass a value through. */
    case EXPR_SLICE_LIT:        /* a view of what its pointer points to */
        return expr_may_yield_stack(pt, e->slice_lit.ptr_expr);
    case EXPR_UNARY_POSTFIX:
        return expr_may_yield_stack(pt, e->unary_postfix.operand);
    case EXPR_GUARD:
        return expr_may_yield_stack(pt, e->guard.body);
    case EXPR_SOME:
        return expr_may_yield_stack(pt, e->some_expr.value);
    case EXPR_OK:
        return expr_may_yield_stack(pt, e->ok_expr.value);
    case EXPR_FIELD:
    case EXPR_DEREF_FIELD:
        return !path_is_plain_data(pt, e) && expr_may_yield_stack(pt, e->field.object);
    case EXPR_INDEX:
        return !path_is_plain_data(pt, e) && elems_may_yield_stack(pt, e->index.object);
    case EXPR_SLICE:
        return expr_may_yield_stack(pt, e->slice.object);
    case EXPR_STRUCT_LIT:
        for (int i = 0; i < e->struct_lit.field_count; i++)
            if (expr_may_yield_stack(pt, e->struct_lit.fields[i].value)) return true;
        return false;
    case EXPR_TUPLE_LIT:
        for (int i = 0; i < e->tuple_lit.elem_count; i++)
            if (expr_may_yield_stack(pt, e->tuple_lit.elems[i])) return true;
        return false;

    /* Yield the value of a branch, a block's last statement or a break. */
    case EXPR_IF:
        return expr_may_yield_stack(pt, e->if_expr.then_body) ||
               expr_may_yield_stack(pt, e->if_expr.else_body);
    case EXPR_MATCH:
        for (int i = 0; i < e->match_expr.arm_count; i++) {
            int bc = e->match_expr.arms[i].body_count;
            if (bc > 0 && expr_may_yield_stack(pt, e->match_expr.arms[i].body[bc - 1]))
                return true;
        }
        return false;
    case EXPR_BLOCK:
        return e->block.count > 0 &&
               expr_may_yield_stack(pt, e->block.stmts[e->block.count - 1]);
    case EXPR_LOOP:
        for (int i = 0; i < e->loop_expr.body_count && !search.found; i++)
            if (e->loop_expr.body[i]) find_stack_break(e->loop_expr.body[i], &search);
        return search.found;

    /* A capturing lambda's context lives in the enclosing frame. */
    case EXPR_FUNC:
        for (int i = 0; i < e->func.body_count && !search.found; i++)
            if (e->func.body[i]) find_local_use(e->func.body[i], &search);
        return search.found;

    /* Static storage, heap results, scalars, and forms that yield no value. A
     * call cannot return a stack pointer: the return check rejects that. */
    case EXPR_INT_LIT:
    case EXPR_FLOAT_LIT:
    case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT:
    case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT:
    case EXPR_CALL:
    case EXPR_FOR:
    case EXPR_BREAK:
    case EXPR_CONTINUE:
    case EXPR_RETURN:
    case EXPR_FREE:
    case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF:
    case EXPR_BIT_CAST:
    case EXPR_HASH:
    case EXPR_ENUM_OF:
    case EXPR_DEFAULT:
    case EXPR_ASSIGN:
    case EXPR_ERR:
    case EXPR_ERROR_NAME:
    case EXPR_LET:
    case EXPR_LET_DESTRUCT:
    case EXPR_TYPE_VAR_REF:
    case EXPR_FN_INST:
    case EXPR_ASSERT:
    case EXPR_STATIC_ASSERT:
    case EXPR_DEFER:
    case EXPR_IGNORE:
    case EXPR_YIELD:
    case EXPR_YIELD_ALL:
    case EXPR_ATOMIC_STORE:
    case EXPR_ERROR:
        return false;
    /* An asm output's provenance is unknown, as a call's result is. */
    case EXPR_ASM:
        return false;
    }
    return false;
}

/* Record the names a pattern binds, as body names and, when `stack`, as
 * stack-derived. */
typedef struct {
    Pretaint *pt;
    bool stack;
} PatternNames;

static void add_pattern_names_rec(Pattern *p, void *names) {
    PatternNames *pn = names;
    if (p->kind == PAT_BINDING) {
        name_set_add(&pn->pt->body_names, p->binding.name);
        if (pn->stack) pretaint_add_name(pn->pt, p->binding.name);
    }
    pattern_for_each_child(p, add_pattern_names_rec, names);
}

static void pretaint_add_pattern_names(Pretaint *pt, Pattern *p, bool stack) {
    PatternNames pn = { pt, stack };
    add_pattern_names_rec(p, &pn);
}

/* Pre-taint the binding a store of `value` into `target` changes, as
 * taint_stored_binding does once the types are known: a later iteration reads
 * back what an earlier one stored, so the tag has to be in place before the
 * body is checked. */
static void pretaint_store(Pretaint *pt, Expr *target, Expr *value) {
    if (!expr_may_yield_stack(pt, value) || path_is_plain_data(pt, target)) return;
    Type *tt = path_type(pt, target);
    if (tt && tt->kind == TYPE_FIXED_ARRAY &&      /* copies the elements in */
        !(type_has_provenance(tt) && elems_may_yield_stack(pt, value))) return;
    Expr *root = target;
    bool contents = false;
    while (root->kind != EXPR_IDENT) {
        if (root->kind == EXPR_GUARD) { root = root->guard.body; continue; }
        bool index = root->kind == EXPR_INDEX;
        if (!index && root->kind != EXPR_FIELD && root->kind != EXPR_DEREF_FIELD) return;
        root = index ? root->index.object : root->field.object;
        Type *ot = path_type(pt, root);
        bool ref = ot && (ot->kind == TYPE_POINTER || ot->kind == TYPE_SLICE);
        if (ref && !index) return;                 /* a field through a pointer */
        if (ref) contents = true;
    }
    LocalBinding *b = scope_find(pt->scope, root->ident.name, false);
    if (!b) {
        pretaint_add_name(pt, root->ident.name);   /* a body-local binding */
        return;
    }
    /* What a `let` container holds can change; the binding itself cannot. */
    Provenance *tag = contents ? &b->elem_prov : &b->prov;
    if ((contents || b->is_mut) && !prov_is_stack(*tag) && type_has_provenance(b->type)) {
        *tag = PROV_STACK;
        pt->changed = true;
    }
}

/* An atomic write to a named cell, `&lv`, is an assignment to lv. */
static void pretaint_atomic_store(Pretaint *pt, Expr *p, Expr *value) {
    if (p->kind == EXPR_UNARY_PREFIX && p->unary_prefix.op == TOK_AMP)
        pretaint_store(pt, p->unary_prefix.operand, value);
}

/* One pre-taint sweep over a loop-body expression tree: taint any in-scope mut
 * binding assigned a may-be-stack value, and collect the body's own names
 * bound to one. The caller repeats sweeps until nothing changes, which covers
 * p = q; q = &x chains in any textual order. A lambda's assignments to what it
 * captured count as the body's: any call may make them. */
static void pretaint_walk(Expr *e, void *pretaint) {
    Pretaint *pt = pretaint;
    switch (e->kind) {
    case EXPR_FUNC:
        for (int i = 0; i < e->func.param_count; i++)
            name_set_add(&pt->body_names, e->func.params[i].name);
        break;
    case EXPR_LET:
        name_set_add(&pt->body_names, e->let_expr.let_name);
        if (expr_may_yield_stack(pt, e->let_expr.let_init))
            pretaint_add_name(pt, e->let_expr.let_name);
        break;
    case EXPR_LET_DESTRUCT:
        pretaint_add_pattern_names(pt, e->let_destruct.pattern,
                                   expr_may_yield_stack(pt, e->let_destruct.init));
        break;
    case EXPR_MATCH: {
        bool stack = expr_may_yield_stack(pt, e->match_expr.subject);
        for (int i = 0; i < e->match_expr.arm_count; i++)
            pretaint_add_pattern_names(pt, e->match_expr.arms[i].pattern, stack);
        break;
    }
    case EXPR_FOR: {
        bool stack = !e->for_expr.range_end && elems_may_yield_stack(pt, e->for_expr.iter);
        if (e->for_expr.var_pattern)
            pretaint_add_pattern_names(pt, e->for_expr.var_pattern, stack);
        else {
            name_set_add(&pt->body_names, e->for_expr.var);
            if (stack) pretaint_add_name(pt, e->for_expr.var);
        }
        if (e->for_expr.index_var) name_set_add(&pt->body_names, e->for_expr.index_var);
        break;
    }
    case EXPR_ASSIGN:
        pretaint_store(pt, e->assign.target, e->assign.value);
        break;
    case EXPR_ATOMIC_STORE:
        pretaint_atomic_store(pt, e->atomic_store.ptr, e->atomic_store.value);
        break;
    case EXPR_ATOMIC_RMW:
        pretaint_atomic_store(pt, e->atomic_rmw.ptr,
            e->atomic_rmw.desired ? e->atomic_rmw.desired : e->atomic_rmw.value);
        break;
    default:
        break;
    }
    expr_for_each_child(e, pretaint_walk, pretaint);
}

/* Pre-taint a loop body to a fixpoint before it is type-checked. */
static void pretaint_loop_body(struct CheckCtx *ctx, Scope *scope, Expr **body, int count) {
    Pretaint pt = { .ctx = ctx, .scope = scope, .changed = true };
    while (pt.changed) {
        pt.changed = false;
        for (int i = 0; i < count; i++)
            if (body[i]) pretaint_walk(body[i], &pt);
    }
    free(pt.body_names.names);
    free(pt.stack_names.names);
}

/* ---- Type checking ---- */

typedef struct ImportScope {
    ImportTable *table;
    struct ImportScope *parent;
} ImportScope;

/* On-demand type-check visited set: a stack-allocated linked list to detect cycles */
typedef struct OnDemandVisited {
    Decl *decl;
    struct OnDemandVisited *next;
} OnDemandVisited;

/* Linked list of parent module symbol tables for arbitrary nesting depth.
 * Enables child modules to see symbols from all ancestor modules. */
typedef struct ModuleScopeChain {
    SymbolTable *members;
    struct ImportScope *import_scope; /* import scope at this module level */
    struct ModuleScopeChain *parent;
} ModuleScopeChain;

/* The one-shot hand-off from a `let` (a local EXPR_LET or a top-level
 * check_decl_let) to the EXPR_FUNC that is its initializer. EXPR_FUNC takes it
 * and clears it before checking the body, so lambdas nested in that body never
 * inherit it. */
typedef struct {
    /* The binding itself, visible inside its own body (self-recursion). */
    const char *self_name;
    const char *self_codegen;
    Type *self_type;             /* partial function type with a mutable placeholder return */
    SrcLoc self_loc;             /* def loc of the binding name (editor go-to-def) */
    /* A top-level function's Symbol: the kind context for its const params. */
    struct Symbol *fn_sym;
} LetToFunc;

typedef struct CheckCtx {
    SymbolTable *symtab;
    Scope *scope;
    Arena *arena;
    Type **loop_break_type;  /* non-NULL when inside a loop; points to break value type */
    ProvPair *loop_break_prov;  /* parallel to loop_break_type: the joined provenance of
                                   the break values, so a loop is a provenance join like
                                   if/match rather than laundering `break &x` */
    bool in_for;             /* true when inside a for loop (break value forbidden) */
    /* Provenance a binding introduced by a pattern / for-loop header inherits
     * from the value it is destructured out of. Set (and restored) around the
     * pattern checkers by their callers; unknown everywhere else. Without it
     * every non-`let` binding form launders its source's tags. */
    ProvPair bind_prov;
    SymbolTable *module_symtab;  /* non-NULL when checking inside a module */
    ModuleScopeChain *parent_modules;  /* chain of ancestor module symtabs (nearest first) */
    const char *current_ns;      /* current namespace for namespace isolation */
    /* Checking a copy of a recursive function's body to find its return type
       (see "Recursive return types"). Errors are muted, no instance is
       registered, and nothing else outlives the check. set_inferring changes it. */
    bool inferring;
    int real_local_id;           /* local_id_counter as it was before inferring */
    LetToFunc pending;           /* hand-off from a `let` to its lambda initializer */
    LambdaCtx *lambda_ctx;       /* capture tracking for lambdas, NULL outside lambdas */
    bool in_static_init;         /* checking the initializer of a global that is
                                    static data, outside any function in it */
    bool is_top_level_init;      /* true when checking the init of a top-level DECL_LET */
    /* Type variables bound by the enclosing generic function while its body is
       being checked (param vars + explicit <> vars). A lambda's parameter types
       may reference only these, since they are fixed per instantiation; any
       other type variable on a lambda parameter is rejected, because a lambda
       cannot be generic (locals have no instantiation machinery). */
    const char **active_type_vars;
    int active_type_var_count;
    /* The Symbol of the top-level generic function whose body is being checked
       (its param_kinds classify each active var as type vs const; a body-only
       use of a prefix var pins its kind lazily here). NULL outside a top-level
       function body; it arrives through `pending.fn_sym`. */
    struct Symbol *active_fn_sym;
    /* True while checking any subtree under a conditional or deferred-execution
       construct (if/match/loop/for/defer, or a lambda body). static_assert is
       unconditional (FC evaluates no branches at compile time), so a placement
       that visually promises conditionality is rejected. */
    bool in_conditional;
    MonoTable *mono_table;       /* global instantiation registry */
    InternTable *intern;         /* for name mangling */
    ImportScope *import_scope;   /* lexically scoped import chain */
    OnDemandVisited *on_demand_visited;  /* cycle detection for on-demand type checking */
    FileImportScopes *file_scopes;  /* per-file import tables, to rebuild scope for on-demand checks */
    /* One-shot flag: set true by check_call only while checking its direct
       callee, so check_expr can allow a generic function in call position but
       reject it in value position (a generic function has no single concrete
       type until instantiated). check_expr clears it on entry, so it applies
       only to the callee node itself. */
    bool in_callee_position;
    /* One-shot: the call being checked is what a loop or yield_all goes over
       (check_seq_source). */
    bool seq_direct;
    /* One-shot flag: set true while checking a `%T` interpolation segment. `%T`
       is compile-time type reflection: it prints the expression's type and
       never emits it as a runtime value, so a generic function is permitted here
       even though it is rejected in ordinary value position. */
    bool in_reflection_position;
    Symbol *builtin_fns[BUILTIN_FN_COUNT];  /* as generic functions, once made (builtin_fn_sym) */
    /* Nonzero while checking an operand the program never evaluates: the
       whole expression of a `%T` segment, which only its type is taken from.
       A name used there is not a capture, since nothing reads it at run
       time; capturing it would give the closure a context field nothing
       uses (an unused variable in the emitted C). */
    int unevaluated_depth;
    /* The node currently being checked sits in a value position, i.e. neither
       of the two one-shot flags above was set for it. Derived by check_expr
       from those flags and saved/restored around the dispatch, so the per-kind
       checker can see what the wrapper consumed. EXPR_FIELD uses it to tell
       `u.a` (a payload variant named as a value, always wrong) from the
       callee of `u.a(5)`. */
    bool in_value_position;
    /* Best-effort source location for type-resolution diagnostics (resolve_type
       has no loc of its own). Set broadly at each expression and precisely at
       function-parameter resolution; it locates "unknown type name" errors. */
    SrcLoc type_loc;
    /* Lexical guard context: true while checking the body of an `unguarded`
       marker (guards suppressed), false otherwise (the default, guards on).
       Codegen tracks the same context in g_guards_suppressed. Used to reject
       non-flipping markers (a `guarded` where guards are already on, an
       `unguarded` inside another). */
    bool guards_suppressed;
    /* Lexical overflow context: true while checking the body of a `checked`
       marker (overflow traps), false otherwise (the default, `unchecked`: wrap).
       Independent of guards_suppressed; the two axes are orthogonal. Codegen
       tracks the same context in g_overflow_checked. Used to reject
       non-flipping markers. */
    bool overflow_checked;
    /* Generic parameters of the struct/union decl whose field types are being
       walked (for_each_member_type). owner_param_kind reads these to classify a
       'x reference in a field's array size or const generic argument when
       there is no active_fn_sym (type bodies have no function symbol). NULL
       outside that walk. */
    const char **td_params;
    uint8_t *td_kinds;
    int td_ntp;
    /* The instances the per-instance check of generic bodies has met, shared
       by every call site (see GenGraph). */
    struct GenGraph *gen_graph;
    /* Functions whose return types the inference could not find, reported once
       every body is checked (report_unknown_results). */
    struct UnknownResults *unknown_results;
} CheckCtx;

static Type *check_expr(CheckCtx *ctx, Expr *e);
static Type *check_expr_inner(CheckCtx *ctx, Expr *e);
static bool names_seq_fn(Expr *e);
static Expr *named_fn(Expr *callee, const Symbol *sym);
static Type *seq_elem(const Type *t);
static LambdaCtx *owner_fn(LambdaCtx *lc);
static Expr *seq_typed(CheckCtx *ctx, ExprKind kind, SrcLoc loc, Type *type);
static const char *heap_advice(Expr *value, Type *vt);
static const char *lend_advice(Expr *value, Type *vt);
static void report_iteration_escape(SrcLoc loc, Expr *value, Type *vt);
static Type *check_seq_run(CheckCtx *ctx, Expr *e);
static Type *make_seq(CheckCtx *ctx, Expr *e);
static void check_decl_let(CheckCtx *ctx, Decl *d);
static Expr *const_fold_expr(CheckCtx *ctx, Expr *e);
static bool is_const_expr(Expr *e);
static Type *check_let_init(CheckCtx *ctx, Expr *init);

/* A copy of a parameter's default made for one call, as the argument the call
 * leaves out: at the call's location and loop depth, with the callee's type
 * variables replaced by the call's type arguments. */
typedef struct {
    SrcLoc loc;
    int loop_level;
    const char **vars;      /* the callee's type parameters, none for a call that is not generic */
    Type **bindings;
    int count;
} ArgCopy;

static Expr *const_clone_expr(CheckCtx *ctx, Expr *src, const ArgCopy *as);

/* An open-addressed map from pointers (Decl*, interned names, tables) to
 * pointer-sized values, growing as it fills. Its storage is in the analysis
 * arena (`arena`, set by ptr_map_init or on first growth): the call-cycle
 * search runs on every analysis, and allocating and freeing its tables on the
 * heap each time costs more, through the allocator returning and refaulting
 * memory, than the search itself. */
typedef struct {
    Arena *arena;
    const void **keys;
    intptr_t *vals;
    int size;             /* a power of two, at least twice the entries */
    int count;
} PtrMap;

static size_t ptr_map_slot(const PtrMap *m, const void *k) {
    size_t h = ((uintptr_t)k >> 3) * (size_t)0x9E3779B97F4A7C15u;
    return h & (size_t)(m->size - 1);
}

static void ptr_map_init(PtrMap *m, Arena *arena, int entries) {
    m->arena = arena;
    m->size = 16;
    while (m->size < entries * 2) m->size *= 2;
    m->keys = arena_alloc(arena, sizeof(void *) * (size_t)m->size);
    m->vals = arena_alloc(arena, sizeof(intptr_t) * (size_t)m->size);
    m->count = 0;
}

static void ptr_map_put(PtrMap *m, const void *k, intptr_t v);

static void ptr_map_grow(PtrMap *m) {
    PtrMap old = *m;
    ptr_map_init(m, old.arena, old.size);
    for (int i = 0; i < old.size; i++)
        if (old.keys[i]) ptr_map_put(m, old.keys[i], old.vals[i]);
}

static void ptr_map_put(PtrMap *m, const void *k, intptr_t v) {
    if ((m->count + 1) * 2 > m->size) ptr_map_grow(m);
    size_t i = ptr_map_slot(m, k);
    while (m->keys[i] && m->keys[i] != k) i = (i + 1) & (size_t)(m->size - 1);
    if (!m->keys[i]) m->count++;
    m->keys[i] = k;
    m->vals[i] = v;
}

/* The value for k, or `missing`. */
static intptr_t ptr_map_get(const PtrMap *m, const void *k, intptr_t missing) {
    if (!m->size) return missing;
    for (size_t i = ptr_map_slot(m, k); m->keys[i]; i = (i + 1) & (size_t)(m->size - 1))
        if (m->keys[i] == k) return m->vals[i];
    return missing;
}

static void ptr_map_clear(PtrMap *m) {
    if (!m->count) return;
    memset(m->keys, 0, sizeof(void *) * (size_t)m->size);
    m->count = 0;
}

/* Make room for one more element in an arena-backed array of `elem`-sized
   items holding *count of *cap, moving it when full. */
static void *arena_array_reserve(Arena *a, void *items, int count, int *cap, size_t elem) {
    if (count < *cap) return items;
    int grown = *cap ? *cap * 2 : 8;
    void *fresh = arena_alloc(a, elem * (size_t)grown);
    if (count) memcpy(fresh, items, elem * (size_t)count);
    *cap = grown;
    return fresh;
}

static Symbol *resolve_symbol(CheckCtx *ctx, const char *name);
static Symbol *table_lookup(SymbolTable *t, const char *name, DeclKind kind);

/* Is `name` a parameter of function `fn` (NULL: none)? */
static bool is_param_name(const Expr *fn, const char *name) {
    for (int i = 0; fn && i < fn->func.param_count; i++)
        if (fn->func.params[i].name == name) return true;
    return false;
}

/* --- Unconditional infinite self-recursion detection ---------------------------
 *
 * A function whose every control-flow path reaches a self-recursive call before it
 * can return or fall off the end never returns. Its generated C is rejected by the
 * C compiler (gcc's -Winfinite-recursion, which is in -Wall -Werror), so we reject
 * it here with a clear FC diagnostic instead. An intentional infinite loop is
 * written `loop ...`; a breakless loop makes no self-call, so it is not flagged
 * (it compiles to `while (1)`).
 *
 * The analysis abstracts each expression to the set of ways control can leave it:
 * complete normally, return from the function, make a self-recursive call, or
 * break/continue an enclosing loop. A function is rejected when its body can leave
 * only via a self-recursive call: no completing path, no return, and no loop exit.
 * It flags only when every path provably self-recurses, so a real base case,
 * reachable on any path, keeps the function accepted. */
enum {
    SR_COMPLETE = 1 << 0,   /* falls off the end normally */
    SR_RETURN   = 1 << 1,   /* a `return [value]` leaves the function */
    SR_SELFREC  = 1 << 2,   /* a self-recursive call is reached */
    SR_BREAK    = 1 << 3,   /* a `break` leaves the enclosing loop */
    SR_CONTINUE = 1 << 4,   /* a `continue` restarts the enclosing loop */
};

/* The function a self-recursive call is judged against: a declared one's symbol
   (NULL for a local), and its lambda. */
typedef struct {
    const Symbol *sym;
    const Expr *fn;
} SelfFn;

/* A call of the function itself, by its own name or its module's. A call of
   another function of its recursive group is excluded: gcc flags direct
   self-recursion only. */
static bool sr_is_self_call(const Expr *e, const SelfFn *self) {
    const Expr *f = e->call.func;
    if (f->kind == EXPR_IDENT && f->ident.is_local) return f->ident.local_fn == self->fn;
    const Symbol *s = f->kind == EXPR_IDENT ? f->ident.resolved_sym
                    : f->kind == EXPR_FIELD ? f->field.resolved_member : NULL;
    return s && self->sym && s->decl == self->sym->decl;
}

static int sr_flow(Expr *e, const SelfFn *self);

/* The outcome of statements or operands run one after another, from the
   outcomes of the first ones (`acc`) and the next (`f`). */
static int sr_then(int acc, int f) {
    return (acc & ~SR_COMPLETE) | f;
}

typedef struct {
    const SelfFn *self;
    int acc;
} SrOperands;

static bool sr_operand(Expr *child, void *ctx) {
    SrOperands *o = ctx;
    o->acc = sr_then(o->acc, sr_flow(child, o->self));
    return !(o->acc & SR_COMPLETE);
}

/* The outcome of evaluating e's operands, in order, up to one that cannot
 * complete. */
static int sr_operands(Expr *e, const SelfFn *self) {
    SrOperands o = { self, SR_COMPLETE };
    expr_any_child(e, sr_operand, &o);
    return o.acc;
}

static int sr_flow_block(Expr **stmts, int count, const SelfFn *self);

/* Outcome set of evaluating one expression. */
static int sr_flow(Expr *e, const SelfFn *self) {
    if (!e) return SR_COMPLETE;
    switch (e->kind) {
    case EXPR_CALL: {
        int f = sr_operands(e, self);
        return (f & SR_COMPLETE) && sr_is_self_call(e, self) ? sr_then(f, SR_SELFREC) : f;
    }
    case EXPR_RETURN: {
        int f = sr_flow(e->return_expr.value, self);
        return f & SR_COMPLETE ? sr_then(f, SR_RETURN) : f;
    }
    case EXPR_BREAK: {
        int f = sr_flow(e->break_expr.value, self);
        return f & SR_COMPLETE ? sr_then(f, SR_BREAK) : f;
    }
    case EXPR_CONTINUE: return SR_CONTINUE;
    case EXPR_BLOCK:    return sr_flow_block(e->block.stmts, e->block.count, self);
    case EXPR_IF: {
        /* A missing `else` completes. */
        int f = sr_flow(e->if_expr.cond, self);
        if (!(f & SR_COMPLETE)) return f;
        return sr_then(f, sr_flow(e->if_expr.then_body, self) |
                          sr_flow(e->if_expr.else_body, self));
    }
    case EXPR_MATCH: {
        /* `match` is exhaustive, so its outcome is the union of its arms; there is
           no implicit completing path. */
        int f = sr_flow(e->match_expr.subject, self);
        if (!(f & SR_COMPLETE)) return f;
        int arms = 0;
        for (int i = 0; i < e->match_expr.arm_count; i++)
            arms |= sr_flow_block(e->match_expr.arms[i].body,
                                  e->match_expr.arms[i].body_count, self);
        return sr_then(f, arms ? arms : SR_COMPLETE);
    }
    case EXPR_BINARY: {
        if (e->binary.op != TOK_AMPAMP && e->binary.op != TOK_PIPEPIPE)
            return sr_operands(e, self);
        /* The right side of && and || may not run. Each side is visited once:
           a chain nests to the left, and twice would double at every level. */
        int l = sr_flow(e->binary.left, self);
        if (!(l & SR_COMPLETE)) return l;
        return sr_then(l, sr_flow(e->binary.right, self)) | SR_COMPLETE;
    }
    case EXPR_LOOP: {
        /* A breakless loop never completes or continues outward on its own; only a
           `break` lets it exit normally. A self-call reached on every iteration path
           makes the loop self-recurse. */
        int f = sr_flow_block(e->loop_expr.body, e->loop_expr.body_count, self);
        int out = 0;
        if (f & SR_RETURN)  out |= SR_RETURN;
        if (f & SR_SELFREC) out |= SR_SELFREC;
        if (f & SR_BREAK)   out |= SR_COMPLETE;
        return out;   /* empty set = clean infinite loop: never returns, no self-call */
    }
    case EXPR_FOR: {
        /* A `for` may iterate zero times, so it can always complete; a body self-call
           is therefore conditional, never on every path. A `return` in the body is
           still reachable; break/continue stay within the loop. */
        int f = sr_flow(e->for_expr.iter, self);
        if (f & SR_COMPLETE) f = sr_then(f, sr_flow(e->for_expr.range_end, self));
        if (!(f & SR_COMPLETE)) return f;
        return f | (sr_flow_block(e->for_expr.body, e->for_expr.body_count, self) & SR_RETURN);
    }
    case EXPR_UNARY_POSTFIX: {
        /* x? returns the failure from the function, which is a way out. */
        int f = sr_operands(e, self);
        return (f & SR_COMPLETE) && e->unary_postfix.op == TOK_QUESTION ? f | SR_RETURN : f;
    }
    case EXPR_ASSERT:
        /* The message is evaluated only when the assertion fails. */
        return sr_flow(e->assert_expr.condition, self);
    /* A lambda's body is its own function; a deferred expression runs at
       scope exit; a static assertion is decided at compile time. */
    case EXPR_FUNC:
    case EXPR_DEFER:
    case EXPR_STATIC_ASSERT:
    case EXPR_ERROR:
        return SR_COMPLETE;
    /* The rest evaluate their operands, then complete. */
    case EXPR_GUARD: case EXPR_IGNORE: case EXPR_LET: case EXPR_YIELD: case EXPR_YIELD_ALL:
    case EXPR_INT_LIT: case EXPR_FLOAT_LIT: case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT: case EXPR_STRING_LIT: case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT: case EXPR_IDENT:
    case EXPR_UNARY_PREFIX: case EXPR_FIELD: case EXPR_DEREF_FIELD:
    case EXPR_INDEX: case EXPR_SLICE: case EXPR_CAST: case EXPR_STRUCT_LIT:
    case EXPR_TUPLE_LIT: case EXPR_ARRAY_LIT: case EXPR_SLICE_LIT:
    case EXPR_ALLOC: case EXPR_FREE: case EXPR_SIZE_OF: case EXPR_ALIGN_OF:
    case EXPR_BIT_CAST: case EXPR_HASH: case EXPR_ENUM_OF: case EXPR_DEFAULT:
    case EXPR_INTERP_STRING: case EXPR_ASSIGN: case EXPR_SOME: case EXPR_OK:
    case EXPR_ERR: case EXPR_ERROR_NAME: case EXPR_LET_DESTRUCT:
    case EXPR_TYPE_VAR_REF: case EXPR_FN_INST:
    case EXPR_ATOMIC_LOAD: case EXPR_ATOMIC_STORE: case EXPR_ATOMIC_RMW: case EXPR_ASM:
        return sr_operands(e, self);
    }
    return SR_COMPLETE;
}

/* Outcome set of a statement sequence: walk until a statement cannot complete, then
   stop (later statements are unreachable). The block completes only if control can
   thread normal completion through every statement. */
static int sr_flow_block(Expr **stmts, int count, const SelfFn *self) {
    int acc = SR_COMPLETE;
    for (int i = 0; i < count && (acc & SR_COMPLETE); i++)
        acc = sr_then(acc, sr_flow(stmts[i], self));
    return acc;
}

/* Function `fn` (declared by `sym`, or local) provably never returns because
   every path self-recurses: a self-call is reachable and no path completes,
   returns, or exits a loop. */
static bool always_self_recurses(const Symbol *sym, const Expr *fn) {
    SelfFn self = { sym, fn };
    return sr_flow_block(fn->func.body, fn->func.body_count, &self) == SR_SELFREC;
}

/* ---- Recursive return types ----
 *
 * A function's results are the value its body ends with and the values it
 * returns, and its return type is theirs. A recursive function's body cannot be
 * checked without that type, so it is found first, from the results whose types
 * do not depend on a call whose type is still unknown. Functions that call each
 * other are a group (RecGroup), where each type found may settle others:
 *
 *   infer_group     checks a copy of each member's body, over and over, until
 *                   every type is known or a round finds none
 *   infer_local     the same for a local function, a group of its own
 *
 * The members are then checked once, in whatever order they are reached, with
 * every type known. Order never matters: a type goes from unknown to known once,
 * and a function's results must agree exactly, so it is the same type whichever
 * result it is read from.
 *
 * While inferring, a call whose type is unknown has TYPE_UNRESOLVED. It passes
 * through the places that hand a value on (a block's last statement, a branch, a
 * returned value), and is dropped freely. Anywhere else (check_operand) it makes
 * the expression that uses it poison, which spreads as it does after an error,
 * except where the type is the same whatever the unknown part's is
 * (type_despite_unknown). A branch that is either gives way to one with a type. */

typedef struct RecGroup {
    Symbol **members;   /* in the order the top-level walk meets them */
    int count;
    bool inferred;      /* infer_group has begun */
    /* The calls between members found so far, by the real check. The group goes by
     * the names a body holds, a local's among them, so it may join functions that do
     * not call each other (is_recursive_call). */
    struct GroupCall *calls;
    int search;         /* numbers the searches of those */
} RecGroup;

typedef struct GroupCall {
    struct GroupCall *next;
    Decl *from, *to;
} GroupCall;

typedef struct UnknownResults {
    struct UnknownResults *next;
    SrcLoc loc;
    const char *names;  /* the functions, as a message lists them */
    bool one;
    bool explained;     /* another error, which the real check reports, is why */
} UnknownResults;

/* Enter or leave inference: errors are muted and the names minted for locals are
 * thrown away. Returns the previous state. Checking a declaration on demand
 * leaves it for as long as that takes. */
static bool set_inferring(CheckCtx *ctx, bool on) {
    bool was = ctx->inferring;
    if (was == on) return was;
    if (on) ctx->real_local_id = local_id_counter;
    else local_id_counter = ctx->real_local_id;
    ctx->inferring = on;
    diag_mute(on);
    return was;
}

/* Is `t` unknown, or a function type whose return type is? No other type is
 * ever built around an unknown one. */
static bool type_is_unknown(const Type *t) {
    while (t && t->kind == TYPE_FUNC) t = t->func.return_type;
    return !t || t->kind == TYPE_UNRESOLVED || type_is_error((Type *)t);
}

/* A call's value used where its type matters, while that type is unknown: `e`
 * becomes poison and the result is true. Outside inference every type is known,
 * unless the group search missed how a call leads back. */
static bool reject_unknown_value(CheckCtx *ctx, Expr *e) {
    if (!e || !e->type || e->type->kind != TYPE_UNRESOLVED) return false;
    if (!ctx->inferring)
        diag_error(e->loc, "cannot tell the type of this call's result: the function "
            "called leads back to this one");
    e->type = type_error();
    return true;
}

/* Check an operand: a child whose value its parent consumes (an argument, an
 * operator's operand, a field's object, an element, ...), as opposed to one
 * whose value becomes the parent's own (a block's last statement, a branch,
 * a returned value) or is dropped. */
static Type *check_operand(CheckCtx *ctx, Expr *e) {
    Type *t = check_expr(ctx, e);
    return reject_unknown_value(ctx, e) ? type_error() : t;
}

/* `ignore e` (`ign`) of an operand of type vt: one that produces no value
   leaves nothing to ignore, an error as a redundant guard marker is. */
static void check_ignored_type(Expr *ign, Type *vt) {
    if (vt && (vt->kind == TYPE_VOID || vt->kind == TYPE_NEVER))
        diag_error(ign->loc, "nothing to ignore: this expression already "
            "produces no value");
}

/* Saved CheckCtx fields for save/restore around on-demand scope switches. */
typedef struct {
    SymbolTable *module_symtab;
    ModuleScopeChain *parent_modules;
    ImportScope *import_scope;
    const char *current_ns;
    Scope *scope;
    bool overflow_checked;
    bool guards_suppressed;
} SavedCtxScope;

static void save_scope(CheckCtx *ctx, SavedCtxScope *saved) {
    *saved = (SavedCtxScope){
        .module_symtab = ctx->module_symtab,
        .parent_modules = ctx->parent_modules,
        .import_scope = ctx->import_scope,
        .current_ns = ctx->current_ns,
        .scope = ctx->scope,
        .overflow_checked = ctx->overflow_checked,
        .guards_suppressed = ctx->guards_suppressed,
    };
}

/* Enter a module's scope from its Symbol's parent chain (set by pass1): its
 * members, the enclosing modules, the imports visible there (its own, its
 * ancestors', its file's) and its namespace, with a fresh global scope and the
 * default overflow and guard axes. The in-order walk enters each top-level
 * module this way, and so does on-demand checking outside that walk, e.g. when
 * a user module calls into a function declared in a stdlib module before the
 * stdlib module has been checked.
 * Without it, bare stub names in the target module's signatures (like
 * `pcg_random*` inside `std::random.pcg_random.next_u32`) would not resolve,
 * leaving the parameter types as unresolved stubs. */
static void enter_module_scope(CheckCtx *ctx, Symbol *mod_sym,
                                          SavedCtxScope *saved) {
    save_scope(ctx, saved);

    enum { MAX_DEPTH = 64 };
    Symbol *chain[MAX_DEPTH];
    int depth = 0;
    for (Symbol *s = mod_sym; s && depth < MAX_DEPTH; s = s->parent) {
        chain[depth++] = s;
    }
    /* chain[0] = mod_sym (innermost); chain[depth-1] = outermost ancestor */

    ImportTable *file_tbl = file_imports_find(ctx->file_scopes,
        mod_sym->decl ? mod_sym->decl->loc.filename : NULL);

    ImportScope *scope = NULL;
    if (file_tbl) {
        ImportScope *fs = arena_alloc(ctx->arena, sizeof(ImportScope));
        fs->table = file_tbl;
        fs->parent = NULL;
        scope = fs;
    }

    /* Build import scope bottom-up (outermost ancestor first). After the
     * i-th iteration, scope = imports visible while checking chain[i]. */
    ImportScope *scope_at_level[MAX_DEPTH];
    for (int i = depth - 1; i >= 0; i--) {
        if (chain[i]->imports) {
            ImportScope *is = arena_alloc(ctx->arena, sizeof(ImportScope));
            is->table = chain[i]->imports;
            is->parent = scope;
            scope = is;
        }
        scope_at_level[i] = scope;
    }

    /* Build parent_modules chain: innermost parent first. chain[0] is the
     * current module, so parents are chain[1..depth-1]. */
    ModuleScopeChain *pc = NULL;
    for (int i = depth - 1; i >= 1; i--) {
        ModuleScopeChain *pcn = arena_alloc(ctx->arena, sizeof(ModuleScopeChain));
        pcn->members = chain[i]->members;
        pcn->import_scope = scope_at_level[i];
        pcn->parent = pc;
        pc = pcn;
    }

    ctx->module_symtab = mod_sym->members;
    ctx->parent_modules = pc;
    ctx->import_scope = scope_at_level[0];
    ctx->current_ns = mod_sym->ns_prefix;
    ctx->scope = scope_new(ctx->arena, NULL);
    ctx->scope->is_global = true;
    /* The callee body is checked at its own definition site, where the overflow
     * and guard axes start at their defaults; a `checked`/`guarded` context in
     * the caller must not leak in and make the callee's own marker look redundant. */
    ctx->overflow_checked = false;
    ctx->guards_suppressed = false;
}

/* On-demand scope setup for a top-level (non-module) let: global members, no
 * parent modules, the let's own file-level imports, a fresh global scope, and a
 * clean overflow/guard context. The global-scope analogue of
 * enter_module_scope. */
static void enter_global_scope_on_demand(CheckCtx *ctx, Symbol *sym,
                                         SavedCtxScope *saved) {
    save_scope(ctx, saved);

    ImportScope *fscope = NULL;
    ImportTable *file_tbl = file_imports_find(ctx->file_scopes,
        sym->decl ? sym->decl->loc.filename : NULL);
    if (file_tbl) {
        fscope = arena_alloc(ctx->arena, sizeof(ImportScope));
        fscope->table = file_tbl;
    }

    ctx->module_symtab = NULL;
    ctx->parent_modules = NULL;
    ctx->import_scope = fscope;
    ctx->current_ns = sym->ns_prefix;
    ctx->scope = scope_new(ctx->arena, NULL);
    ctx->scope->is_global = true;
    ctx->overflow_checked = false;
    ctx->guards_suppressed = false;
}

static void restore_scope(CheckCtx *ctx, SavedCtxScope *saved) {
    ctx->module_symtab = saved->module_symtab;
    ctx->parent_modules = saved->parent_modules;
    ctx->import_scope = saved->import_scope;
    ctx->current_ns = saved->current_ns;
    ctx->scope = saved->scope;
    ctx->overflow_checked = saved->overflow_checked;
    ctx->guards_suppressed = saved->guards_suppressed;
}

/* The frames that entering a nested module links into ctx; they must live
 * until the matching restore_scope(ctx, &frame.saved). */
typedef struct {
    SavedCtxScope saved;
    ImportScope imports;
    ModuleScopeChain parent;
} SubmoduleFrame;

/* Enter nested module `sub` of the module being walked: its members become the
 * current table, its imports go on the import chain, and the current module
 * (with the imports it saw) joins the parent chain. */
static void enter_submodule(CheckCtx *ctx, Symbol *sub, SubmoduleFrame *f) {
    save_scope(ctx, &f->saved);
    f->imports = (ImportScope){ .table = sub->imports, .parent = ctx->import_scope };
    if (sub->imports) ctx->import_scope = &f->imports;
    f->parent = (ModuleScopeChain){ .members = ctx->module_symtab,
                                    .import_scope = f->saved.import_scope,
                                    .parent = ctx->parent_modules };
    if (ctx->module_symtab) ctx->parent_modules = &f->parent;
    ctx->module_symtab = sub->members;
}

/* Type-check the module-or-global let `sym` on demand, because its type is needed
 * before the natural top-level walk reaches it. Sets up ctx as if we were at the
 * let's own definition site (its enclosing module's scope and file imports, or
 * the global scope), checks the body, then restores. Cycle detection is the
 * caller's job (the diagnostic wording varies by how the name was resolved). */
static void enter_decl_scope(CheckCtx *ctx, Symbol *sym, SavedCtxScope *saved) {
    if (sym->parent)
        enter_module_scope(ctx, sym->parent, saved);
    else
        enter_global_scope_on_demand(ctx, sym, saved);
}

/* What checking a let away from its place in the walk changes and restores. */
typedef struct {
    SavedCtxScope scope;
    const char **td_params;
    uint8_t *td_kinds;
    int td_ntp;
} SavedLetScope;

static void enter_let_scope(CheckCtx *ctx, Symbol *sym, SavedLetScope *saved) {
    enter_decl_scope(ctx, sym, &saved->scope);
    /* A named constant in a field type is checked from a type body, whose
     * generic parameters are not the let's. */
    saved->td_params = ctx->td_params;
    saved->td_kinds = ctx->td_kinds;
    saved->td_ntp = ctx->td_ntp;
    ctx->td_params = NULL;
    ctx->td_kinds = NULL;
    ctx->td_ntp = 0;
}

static void leave_let_scope(CheckCtx *ctx, SavedLetScope *saved) {
    ctx->td_params = saved->td_params;
    ctx->td_kinds = saved->td_kinds;
    ctx->td_ntp = saved->td_ntp;
    restore_scope(ctx, &saved->scope);
}

static void run_let_on_demand(CheckCtx *ctx, Symbol *sym) {
    SavedLetScope saved;
    enter_let_scope(ctx, sym, &saved);
    bool was = set_inferring(ctx, false);
    check_decl_let(ctx, sym->decl);
    set_inferring(ctx, was);
    leave_let_scope(ctx, &saved);
}

/* Look up a name in the import scope chain (innermost first = shadowing).
 * Searches from `scope` up to (but not including) `stop`.
 * Pass stop=NULL to search the entire chain. */
static Symbol *import_scope_lookup_until(ImportScope *scope, const char *name,
                                         ImportScope *stop) {
    for (ImportScope *s = scope; s && s != stop; s = s->parent) {
        if (s->table) {
            for (int i = s->table->count - 1; i >= 0; i--) {
                ImportRef *ref = &s->table->entries[i];
                if (ref->local_name == name) return ref->sym;
            }
        }
    }
    return NULL;
}

static Symbol *import_scope_lookup_kind_until(ImportScope *scope, const char *name,
                                              DeclKind kind, ImportScope *stop) {
    for (ImportScope *s = scope; s && s != stop; s = s->parent) {
        if (s->table) {
            for (int i = s->table->count - 1; i >= 0; i--) {
                ImportRef *ref = &s->table->entries[i];
                if (ref->local_name == name && ref->kind == kind) return ref->sym;
            }
        }
    }
    return NULL;
}

/* Namespace-aware global symtab lookup for non-module symbols.
 * Top-level declarations are registered with ns_prefix set to their enclosing
 * namespace (or NULL for global::); lookup returns only entries whose
 * ns_prefix matches current_ns. Declarations with the same name may coexist
 * across namespaces, so the scan walks all entries rather than stopping at the
 * first name match.
 *
 * Module-scoped types are registered under mangled names (e.g. "fc__m__entry"),
 * so they don't collide with top-level user-visible names. A mangled name
 * carries its own namespace, so it is matched from every namespace rather than
 * filtered (the same rule as symtab_lookup_kind_ns). */
static Symbol *global_lookup(SymbolTable *symtab, const char *name, const char *current_ns) {
    return symtab_lookup_ns(symtab, name, current_ns);
}

static Symbol *global_lookup_kind(SymbolTable *symtab, const char *name, DeclKind kind,
                                  const char *current_ns) {
    return symtab_lookup_kind_ns(symtab, name, kind, current_ns);
}

/* A lookup filter: one declaration kind, any type (a struct, union or enum),
 * or any. */
#define ANY_DECL_KIND ((DeclKind)-1)
#define ANY_TYPE_KIND ((DeclKind)-2)

static bool is_type_decl_kind(DeclKind k);

static Symbol *table_lookup(SymbolTable *t, const char *name, DeclKind kind) {
    if (kind == ANY_DECL_KIND) return symtab_lookup(t, name);
    if (kind == ANY_TYPE_KIND) return symtab_lookup_type(t, name);
    return symtab_lookup_kind(t, name, kind);
}

/* The innermost import of a struct, union or enum named `name`, searching
 * from `scope` up to (not including) `stop`. */
static Symbol *import_scope_lookup_type_until(ImportScope *scope, const char *name,
                                              ImportScope *stop) {
    for (ImportScope *s = scope; s && s != stop; s = s->parent) {
        if (!s->table) continue;
        for (int i = s->table->count - 1; i >= 0; i--) {
            ImportRef *ref = &s->table->entries[i];
            if (ref->local_name == name && is_type_decl_kind(ref->kind)) return ref->sym;
        }
    }
    return NULL;
}

static Symbol *imports_lookup(ImportScope *imp, const char *name, DeclKind kind,
                              ImportScope *stop) {
    if (kind == ANY_DECL_KIND) return import_scope_lookup_until(imp, name, stop);
    if (kind == ANY_TYPE_KIND) return import_scope_lookup_type_until(imp, name, stop);
    return import_scope_lookup_kind_until(imp, name, kind, stop);
}

/* A struct, union or enum named `name` in the global table, in namespace
 * `ns`: a struct, else a union, else an enum, as symtab_lookup_type orders
 * them. */
static Symbol *global_lookup_type(SymbolTable *symtab, const char *name, const char *ns) {
    Symbol *s = global_lookup_kind(symtab, name, DECL_STRUCT, ns);
    if (!s) s = global_lookup_kind(symtab, name, DECL_UNION, ns);
    if (!s) s = global_lookup_kind(symtab, name, DECL_ENUM, ns);
    return s;
}

/* Where name resolution found a symbol: a member table, one level of imports
 * (the scopes from `imports` up to `imports_stop`), or neither (the global
 * table). */
typedef struct {
    Symbol *sym;
    SymbolTable *members;
    ImportScope *imports;
    ImportScope *imports_stop;
} Resolution;

/* The name resolution order, interleaved by module level: at each level its
 * members, then its imports, before moving to the parent, so a child's import
 * can shadow a parent's member (imports follow the same lexical scoping rules
 * as let bindings).
 *
 * Order: module_symtab -> current imports -> parent[0] members -> parent[0]
 *        imports -> ... -> remaining imports -> global. A module found in the
 *        global table is the current namespace's. */
static Resolution resolve_name(CheckCtx *ctx, const char *name, DeclKind kind) {
    Resolution r = {0};
    if (ctx->module_symtab && (r.sym = table_lookup(ctx->module_symtab, name, kind))) {
        r.members = ctx->module_symtab;
        return r;
    }
    ImportScope *imp = ctx->import_scope;
    for (ModuleScopeChain *p = ctx->parent_modules; ; p = p->parent) {
        ImportScope *stop = p ? p->import_scope : NULL;
        if ((r.sym = imports_lookup(imp, name, kind, stop))) {
            r.imports = imp;
            r.imports_stop = stop;
            return r;
        }
        if (!p) break;
        if ((r.sym = table_lookup(p->members, name, kind))) {
            r.members = p->members;
            return r;
        }
        imp = p->import_scope;
    }
    if (kind == DECL_MODULE)
        r.sym = symtab_lookup_module(ctx->symtab, name, ctx->current_ns);
    else if (kind == ANY_TYPE_KIND)
        r.sym = global_lookup_type(ctx->symtab, name, ctx->current_ns);
    else if (kind != ANY_DECL_KIND)
        r.sym = global_lookup_kind(ctx->symtab, name, kind, ctx->current_ns);
    else if (!(r.sym = global_lookup(ctx->symtab, name, ctx->current_ns)))
        r.sym = symtab_lookup_module(ctx->symtab, name, ctx->current_ns);
    return r;
}

static Symbol *resolve_symbol(CheckCtx *ctx, const char *name) {
    return resolve_name(ctx, name, ANY_DECL_KIND).sym;
}

static Symbol *resolve_symbol_kind(CheckCtx *ctx, const char *name, DeclKind kind) {
    return resolve_name(ctx, name, kind).sym;
}

/* An identifier that resolves to a module may name a companion module: one that
 * shares its name with a struct, union or enum visible here. When it does, bind the
 * EXPR_IDENT to the type with the module recorded as its companion (the shape
 * EXPR_FIELD/find_callee_symbol expect: try module members first, fall through to
 * variant construction on a miss). Whether name lookup finds the type or the
 * module first depends on registration order; bind_resolved_symbol's type branch
 * records the companion module, and this handles the module-first case.
 * `companion_type` is the type half (companion_of; NULL if none, in which
 * case this is a plain module and the function is a no-op). Returns true and sets
 * e->type when it bound a companion type. */
static bool bind_companion_type(Expr *e, Symbol *mod_sym, Symbol *companion_type) {
    if (!companion_type || !companion_type->type) return false;
    e->ident.resolved_sym = companion_type;
    e->ident.companion_module = mod_sym;
    e->type = companion_type->type;
    return true;
}

static bool check_let_on_demand(CheckCtx *ctx, Symbol *sym);

/* Type-check the module-or-global let `sym` now, because a use needs its type
 * before the top-level walk has reached it. Returns false, checking nothing,
 * when `sym` is already being checked further up: the use is part of a
 * cycle, which the caller reports. */
static bool check_let_on_demand(CheckCtx *ctx, Symbol *sym) {
    for (OnDemandVisited *v = ctx->on_demand_visited; v; v = v->next)
        if (v->decl == sym->decl) {
            /* Reached again through a function it names: inference has its type. */
            Type *t = sym->decl->let.inferred;
            if (!t || t->kind == TYPE_UNRESOLVED || type_is_error(t)) return false;
            sym->type = t;
            return true;
        }
    OnDemandVisited vis = { .decl = sym->decl, .next = ctx->on_demand_visited };
    ctx->on_demand_visited = &vis;
    run_let_on_demand(ctx, sym);
    ctx->on_demand_visited = vis.next;
    return true;
}

/* Report a use of the let `name` (as the use spells it: `x` or `mod.x`)
 * reached again while its own type is being checked (check_let_on_demand
 * returned false). `via_import` when the use reached it through an import. */
static Type *report_let_cycle(Expr *e, const char *name, bool via_import) {
    diag_error(e->loc, "circular dependency: '%s' depends on itself%s",
               name, via_import ? " through imports" : "");
    return poison(e);
}

static bool is_type_decl_kind(DeclKind k) {
    return k == DECL_STRUCT || k == DECL_UNION || k == DECL_ENUM;
}

/* Bind identifier `e` to the non-local symbol name resolution found for it.
 * `companion` is the other half of a companion pair (companion_of: the
 * module sharing a type's name, or the type sharing a module's name), or
 * NULL. A let whose type is not known yet is checked on demand;
 * `via_import` words the cycle diagnostic for a let reached through an
 * import. */
static Type *bind_resolved_symbol(CheckCtx *ctx, Expr *e, Symbol *sym, Symbol *companion,
                                  bool via_import) {
    if (is_type_decl_kind(sym->kind)) {
        e->ident.resolved_sym = sym;
        e->ident.companion_module = companion;
        e->type = sym->type;
        return e->type;
    }
    if (sym->kind == DECL_MODULE) {
        if (bind_companion_type(e, sym, companion)) return e->type;
        e->ident.resolved_sym = sym;
        e->type = type_void();  /* placeholder; resolved by EXPR_FIELD */
        return e->type;
    }
    bool is_let = sym->decl && sym->decl->kind == DECL_LET;
    if (is_let && !sym->type && !check_let_on_demand(ctx, sym))
        return report_let_cycle(e, e->ident.name, via_import);
    if (is_let) {
        if (sym->decl->let.codegen_name) e->ident.codegen_name = sym->decl->let.codegen_name;
        e->ident.is_mut = sym->decl->let.is_mut;
    }
    if (!sym->type) {
        diag_error(e->loc, "use of '%s' before its type is resolved", e->ident.name);
        return poison(e);
    }
    e->ident.resolved_sym = sym;
    e->type = sym->type;
    return e->type;
}

/* The other half of `sym`'s companion pair (a struct, union or enum and a
 * module sharing the name `name`): the module, or the type, that ordinary name
 * resolution finds for that kind from here, at whatever level each half was
 * declared or imported. A type and a module never hide each other (spec:
 * Type-associated modules). NULL when there is none. */
static Symbol *companion_of(CheckCtx *ctx, Symbol *sym, const char *name) {
    if (is_type_decl_kind(sym->kind)) return resolve_name(ctx, name, DECL_MODULE).sym;
    if (sym->kind == DECL_MODULE) return resolve_name(ctx, name, ANY_TYPE_KIND).sym;
    return NULL;
}

/* True when an already-checked expression denotes a type, not a value: a bare
 * struct/union/enum name (or a module-member path to one) that no consumer
 * (field access, variant construction, struct literal) claimed. Binding one
 * would leak the raw type name into the emitted C. */
static bool expr_is_type_ref(Expr *e) {
    if (e->kind == EXPR_IDENT && e->ident.resolved_sym &&
        (e->ident.resolved_sym->kind == DECL_STRUCT ||
         e->ident.resolved_sym->kind == DECL_UNION ||
         e->ident.resolved_sym->kind == DECL_ENUM))
        return true;
    if (e->kind == EXPR_FIELD && e->field.resolved_member &&
        !e->field.is_variant_constructor && !e->field.is_type_property &&
        (e->field.resolved_member->kind == DECL_STRUCT ||
         e->field.resolved_member->kind == DECL_UNION ||
         e->field.resolved_member->kind == DECL_ENUM))
        return true;
    return false;
}

/* Walk into trailing blocks / guard wrappers so a diagnostic about a dropped
 * value lands on the expression that actually produced it, not the enclosing
 * block. */
static Expr *ignore_site(Expr *stmt) {
    for (;;) {
        if (stmt->kind == EXPR_BLOCK && stmt->block.count > 0) {
            stmt = stmt->block.stmts[stmt->block.count - 1];
        } else if (stmt->kind == EXPR_GUARD) {
            stmt = stmt->guard.body;
        } else {
            break;
        }
    }
    return stmt;
}

/* A result in statement position is a silently dropped failure, the one
 * outcome the carrier exists to prevent, so it is an error. `ignore expr` and
 * `let _ = expr` are the explicit ignores. `defer` is exempt: its value
 * expression is not checked through check_dropped_value, so it never reaches
 * this check. Only results are guarded: a plain value (e.g. a byte count) that
 * a call returns stays legal to drop, C-style. */
static void check_result_ignore(Expr *stmt, Type *t) {
    if (!t || t->kind != TYPE_RESULT) return;
    Expr *site = ignore_site(stmt);
    diag_error(site->loc, "%s result ignored: a dropped result silently loses its "
        "failure; match on it, propagate with '?', unwrap with '!', or ignore "
        "explicitly with 'ignore ...' (or 'let _ = ...')", type_name(t));
}

/* Whether running `e` does anything beyond making its value. An `if`, `match`
 * or block does what its parts do; expr_has_side_effects counts each as an
 * effect without looking. */
static bool statement_acts(Expr *e, void *ctx) {
    if (e->kind == EXPR_IF || e->kind == EXPR_MATCH || e->kind == EXPR_BLOCK)
        return expr_any_child(e, statement_acts, ctx);
    return expr_has_side_effects(e);
}

/* A dropped value whose expression does nothing else is a statement with no
 * effect, as `x = x` is, and an error for the same reason: `x == 5` meant as
 * `x = 5`, `flush` meant as `flush()`. Only what cannot act is rejected: a call
 * anywhere in the expression makes the statement legal, and so does an unwrap
 * written as the statement itself, which asserts. */
static void check_statement_acts(Expr *stmt, Type *t) {
    if (!t || t->kind == TYPE_VOID || t->kind == TYPE_RESULT ||
        t->kind == TYPE_UNRESOLVED || type_is_never(t) || type_is_error(t))
        return;
    Expr *site = ignore_site(stmt);
    if (site->kind == EXPR_UNARY_POSTFIX || statement_acts(site, NULL)) return;
    if (t->kind == TYPE_FUNC &&
        (site->kind == EXPR_IDENT || site->kind == EXPR_FIELD ||
         site->kind == EXPR_DEREF_FIELD)) {
        const char *name = site->kind == EXPR_IDENT ? site->ident.name : site->field.name;
        diag_error(site->loc, "statement has no effect: '%s' is named but not called; "
            "write '%s(%s)' to call it", name, name, t->func.param_count ? "..." : "");
    } else if (site->kind == EXPR_BINARY && site->binary.op == TOK_EQEQ) {
        diag_error(site->loc, "statement has no effect: '==' compares, and the result "
            "is dropped; write '=' to assign");
    } else {
        diag_error(site->loc, "statement has no effect: its value is computed and "
            "dropped; use the value, or remove the statement");
    }
}

/* The checks on a value of type `t` that nothing uses. */
static void check_dropped_value(Expr *stmt, Type *t) {
    check_result_ignore(stmt, t);
    check_statement_acts(stmt, t);
}

/* tail_used: whether the last statement's value flows onward (function return
 * value, block value). Loop/for bodies pass false: their tails are discarded
 * every iteration (a loop's value comes only from `break v`).
 *
 * A statement after one that never completes (a `return`, `break` or
 * `continue`, or an `if` or `match` whose every branch ends in one) cannot run,
 * so it is an error, reported once for the block. The block then never
 * completes either, whatever its last statement's type. */
static Type *check_block(CheckCtx *ctx, Expr **stmts, int count, bool tail_used) {
    Type *last = type_void();
    bool diverged = false;
    for (int i = 0; i < count; i++) {
        if (!diverged && type_is_never(last)) {
            diverged = true;
            diag_error(stmts[i]->loc, "unreachable code: the statement before this "
                "never completes");
        }
        Type *t = check_expr(ctx, stmts[i]);
        if (!diverged) {
            last = t;
            if (i < count - 1 || !tail_used) check_dropped_value(stmts[i], t);
        }
    }
    return last;
}

/* Can the code being checked name `sym`, a member of a module? A private
 * member is seen throughout its module, the modules nested in it included. */
static bool member_visible(CheckCtx *ctx, const Symbol *sym) {
    if (!sym->is_private || !sym->parent) return true;
    const SymbolTable *owner = sym->parent->members;
    if (ctx->module_symtab == owner) return true;
    for (ModuleScopeChain *p = ctx->parent_modules; p; p = p->parent)
        if (p->members == owner) return true;
    return false;
}

/* Report a member that member_visible refuses. */
static void report_private_member(SrcLoc loc, const Symbol *sym) {
    diag_error(loc, "cannot access private member '%s' of module '%s'",
        sym->name, sym->parent->name);
}

/* Look up a dotted name (e.g., "module.type" or "a.b.type") by walking the module chain.
 * Returns the symbol for the final member, or NULL if any segment is not found.
 * *out_hidden, when given, is set to the first segment that is private where
 * the name is written, or to NULL. */
static Symbol *resolve_dotted_name_ex(CheckCtx *ctx, const char *dotted_name,
                                      Symbol **out_hidden) {
    Symbol *hidden = NULL;
    if (out_hidden) *out_hidden = NULL;
    const char *dot = strchr(dotted_name, '.');
    if (!dot) return NULL;

    const char *path = dotted_name;
    Symbol *mod_sym = NULL;
    while (dot) {
        int seg_len = (int)(dot - path);
        const char *seg_name = intern(ctx->intern, path, seg_len);
        if (!mod_sym) {
            mod_sym = resolve_symbol_kind(ctx, seg_name, DECL_MODULE);
        } else {
            mod_sym = mod_sym->members ?
                symtab_lookup_kind(mod_sym->members, seg_name, DECL_MODULE) : NULL;
            if (mod_sym && !hidden && !member_visible(ctx, mod_sym)) hidden = mod_sym;
        }
        if (!mod_sym) return NULL;
        path = dot + 1;
        dot = strchr(path, '.');
    }
    if (!mod_sym || !mod_sym->members) return NULL;
    const char *member_name = intern_cstr(ctx->intern, path);
    Symbol *sym = symtab_lookup_type(mod_sym->members, member_name);
    if (!sym) sym = symtab_lookup(mod_sym->members, member_name);
    if (sym && !hidden && !member_visible(ctx, sym)) hidden = sym;
    if (out_hidden) *out_hidden = hidden;
    return sym;
}

static Symbol *resolve_dotted_name(CheckCtx *ctx, const char *dotted_name) {
    return resolve_dotted_name_ex(ctx, dotted_name, NULL);
}

/* The struct, union or enum a type name resolves to from the current scope,
 * dotted (`m.point`) or bare. Filtering by kind keeps a companion module from
 * answering for its type. */
static Symbol *resolve_type_symbol(CheckCtx *ctx, const char *name) {
    Symbol *sym = strchr(name, '.') ? resolve_dotted_name(ctx, name) : NULL;
    if (!sym) sym = resolve_symbol_kind(ctx, name, DECL_STRUCT);
    if (!sym) sym = resolve_symbol_kind(ctx, name, DECL_UNION);
    if (!sym) sym = resolve_symbol_kind(ctx, name, DECL_ENUM);
    return sym;
}

static void register_concrete_tuple(CheckCtx *ctx, Type *tup);

/* A written name that goes through or ends at something private to another
 * module. Every place that turns a written name into a type or a constant
 * judges it here (an expression's `m.x` is judged by check_module_member).
 * Returns true when it reported (the caller poisons). */
static bool reject_hidden_name(CheckCtx *ctx, const char *name, SrcLoc loc) {
    Symbol *hidden;
    if (!resolve_dotted_name_ex(ctx, name, &hidden) || !hidden) return false;
    report_private_member(loc, hidden);
    return true;
}

/* A generic type name written without its type arguments is not a type: its
 * type variables are unbound, so it has no layout and `fc__box` would be
 * referenced but never defined. Every `<...>` spelling flows through
 * instantiate_written, which judges the argument count and kinds; the bare
 * name never reaches it, so every place that turns a written name into a type
 * judges it here. Returns true when it reported (the caller poisons).
 *
 * Takes the pieces rather than a node because the same name can arrive in
 * two representations: an unresolved TYPE_STUB (the usual case, and the only
 * one a field type has) and a resolved TYPE_STRUCT/TYPE_UNION with
 * `type_arg_count == 0`. */
static bool reject_bare_generic_type(Symbol *sym, const char *disp,
                                     int type_arg_count, SrcLoc loc) {
    if (!sym || !sym->is_generic || sym->type_param_count <= 0) return false;
    if (type_arg_count != 0) return false;
    if (sym->kind != DECL_STRUCT && sym->kind != DECL_UNION) return false;
    if (!disp) return false;
    diag_error(loc, "generic %s '%s' requires explicit type arguments: %s<...>",
               sym->kind == DECL_UNION ? "union" : "struct", disp, disp);
    return true;
}

/* The converse: generic arguments written on a name that takes none
 * (`plain<i32>`), which would otherwise be dropped without a word. Judged at
 * the same places as reject_bare_generic_type. Returns true when it reported
 * (the caller poisons). */
static bool reject_args_on_plain_type(Symbol *sym, const char *disp,
                                      int type_arg_count, SrcLoc loc) {
    if (!sym || type_arg_count == 0) return false;
    if (sym->is_generic && sym->type_param_count > 0) return false;
    const char *what = sym->kind == DECL_STRUCT ? "struct "
                     : sym->kind == DECL_UNION  ? "union "
                     : sym->kind == DECL_ENUM   ? "enum " : "";
    diag_error(loc, "%s'%s' is not generic; it takes no generic arguments", what, disp);
    return true;
}

/* Walk a type tree and rewrite TYPE_STUB names to their canonical mangled
 * form. For dotted names (e.g., "a.foo") resolve via the module chain; for
 * bare names (e.g., "point" from a member import) resolve via the normal
 * scope chain. Mutates in place. Codegen's resolve_struct_stub then finds
 * the type via the global symtab.
 *
 * This is the field-type counterpart to the resolve_type path used for
 * function parameters and expressions. The node stays a TYPE_STUB (not the
 * full struct type) to avoid creating cycles for self-referential structs
 * like `node { next: node*? }`. */
static void canonicalize_field_stubs(CheckCtx *ctx, Type *t) {
    diag_stack_check_here();
    if (!t) return;
    switch (t->kind) {
    case TYPE_POINTER: canonicalize_field_stubs(ctx, t->pointer.pointee); return;
    case TYPE_OPTION:  canonicalize_field_stubs(ctx, t->option.inner); return;
    case TYPE_RESULT:  canonicalize_field_stubs(ctx, t->result.inner); return;
    case TYPE_SLICE:   canonicalize_field_stubs(ctx, t->slice.elem); return;
    case TYPE_FIXED_ARRAY:
        /* The size was folded by normalize_type_sizes, which runs first. */
        canonicalize_field_stubs(ctx, t->fixed_array.elem);
        return;
    case TYPE_STRUCT:
        /* A tuple field type: canonicalize element stub names, then name+register
         * this tuple in place so the struct decl's own field-type object carries
         * the mangled name. Codegen's by-value dependency sort reads that name to
         * order the tuple's typedef before this struct. */
        if (t->struc.is_tuple) {
            for (int i = 0; i < t->struc.field_count; i++)
                canonicalize_field_stubs(ctx, t->struc.fields[i].type);
            if (!type_contains_type_var(t))
                register_concrete_tuple(ctx, t);
            return;
        }
        /* A named struct field type is kept as a stub, in a module too (pass1
         * only renames it). Should one arrive resolved, a bare generic needs
         * the same judgment as at the TYPE_STUB arm. */
        reject_bare_generic_type(t->struc.resolved_sym,
            t->struc.qualified_name ? t->struc.qualified_name : t->struc.name,
            t->struc.type_arg_count, ctx->type_loc);
        return;
    case TYPE_UNION:
        reject_bare_generic_type(t->unio.resolved_sym,
            t->unio.qualified_name ? t->unio.qualified_name : t->unio.name,
            t->unio.type_arg_count, ctx->type_loc);
        return;
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            canonicalize_field_stubs(ctx, t->func.param_types[i]);
        canonicalize_field_stubs(ctx, t->func.return_type);
        return;
    case TYPE_STUB:
        for (int i = 0; i < t->stub.type_arg_count; i++)
            canonicalize_field_stubs(ctx, t->stub.type_args[i]);
        if (t->stub.name) {
            if (reject_hidden_name(ctx, t->stub.name, ctx->type_loc)) return;
            Symbol *sym = resolve_type_symbol(ctx, t->stub.name);
            if (sym && sym->type) {
                const char *disp = t->stub.qualified_name ? t->stub.qualified_name
                                                          : t->stub.name;
                if (reject_bare_generic_type(sym, disp, t->stub.type_arg_count,
                                             ctx->type_loc) ||
                    reject_args_on_plain_type(sym, disp, t->stub.type_arg_count,
                                              ctx->type_loc))
                    return;
                type_stub_take_name(t, sym->type);
            } else if (!type_contains_type_var(t)) {
                /* A concrete (non-generic) stub that resolves to no struct or
                 * union is an unknown type. Left alone, the raw name would leak
                 * into the generated C and fail the C compile; report it here,
                 * as resolve_type does for an unknown function-parameter type.
                 * (Stubs still carrying type variables are generic templates
                 * resolved later at monomorphization, so skip those.) */
                diag_error(ctx->type_loc, "unknown type name '%s'", t->stub.name);
            }
        }
        return;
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
        return;
    }
}

/* Apply `fn` to each field or payload type of a struct or union decl, under
 * the decl's generic parameters. ctx->type_loc is set to each field/variant's
 * source loc first, so what `fn` reports is reported at that field rather
 * than a stale location. A type `fn` reported is poisoned: every use of the
 * field resolves its type again, and would report it again. */
static void for_each_member_type(CheckCtx *ctx, Decl *d, void (*fn)(CheckCtx *, Type *)) {
    const char **saved_params = ctx->td_params;
    uint8_t *saved_kinds = ctx->td_kinds;
    int saved_ntp = ctx->td_ntp;
    if (d->kind == DECL_STRUCT) {
        ctx->td_params = d->struc.type_params;
        ctx->td_kinds = d->struc.param_kinds;
        ctx->td_ntp = d->struc.type_param_count;
        for (int i = 0; i < d->struc.field_count; i++) {
            ctx->type_loc = d->struc.fields[i].loc;
            int errs = diag_error_count();
            fn(ctx, d->struc.fields[i].type);
            if (diag_error_count() > errs) d->struc.fields[i].type = type_error();
        }
    } else if (d->kind == DECL_UNION) {
        ctx->td_params = d->unio.type_params;
        ctx->td_kinds = d->unio.param_kinds;
        ctx->td_ntp = d->unio.type_param_count;
        for (int i = 0; i < d->unio.variant_count; i++) {
            ctx->type_loc = d->unio.variants[i].loc;
            int errs = diag_error_count();
            fn(ctx, d->unio.variants[i].payload);
            if (diag_error_count() > errs) d->unio.variants[i].payload = type_error();
        }
    }
    ctx->td_params = saved_params;
    ctx->td_kinds = saved_kinds;
    ctx->td_ntp = saved_ntp;
}

/* Canonicalize stub names in all field/payload types of a struct/union decl. */
static void canonicalize_decl_field_stubs(CheckCtx *ctx, Decl *d) {
    for_each_member_type(ctx, d, canonicalize_field_stubs);
}

/* Register a fully-concrete tuple struct so codegen emits its typedef, generated
 * == function, and default. Idempotent via the mono table's dedup-by-name. Sets
 * the tuple's canonical interned name. Element types must already be resolved and
 * fully concrete (no type variables). */
static void register_concrete_tuple(CheckCtx *ctx, Type *tup) {
    const char *name = tuple_canonical_name(ctx->intern,
                                            tup->struc.fields, tup->struc.field_count);
    tup->struc.name = name;
    tup->struc.qualified_name = name;
    Type *noargs[1] = {0};   /* non-NULL placeholder; count 0 means it's never read */
    const char *mangled = mono_register(ctx->mono_table, ctx->arena, ctx->intern,
                                        name, NULL, noargs, 0, NULL, DECL_STRUCT,
                                        NULL, 0);
    MonoInstance *mi = mono_find(ctx->mono_table, mangled);
    if (mi && !mi->concrete_type) {
        /* Deep copy so the in-place name canonicalization below cannot mutate a
         * field subtree still shared with the live tuple expression type. */
        Type *ct = type_deep_copy(ctx->arena, tup);
        mono_resolve_type_names(ctx->mono_table, ctx->arena, ctx->intern, ct);
        mi->concrete_type = ct;
    }
}

static bool refs_const_param_child(Expr *e, void *unused);

/* Does this (already-checked) expression reference a const generic param,
 * anywhere in it? */
static bool expr_refs_const_param(Expr *e) {
    if (!e) return false;
    if (e->kind == EXPR_TYPE_VAR_REF) return e->type_var_ref.is_const_param;
    return expr_any_child(e, refs_const_param_child, NULL);
}

static bool refs_const_param_child(Expr *e, void *unused) {
    (void)unused;
    return expr_refs_const_param(e);
}

static Type *resolve_type(CheckCtx *ctx, Type *t);

static bool mentions_type_var_child(Expr *e, void *unused);

/* Does this (possibly unchecked) expression tree mention a 'x variable,
 * anywhere in it? */
static bool expr_mentions_type_var(Expr *e) {
    if (!e) return false;
    if (e->kind == EXPR_TYPE_VAR_REF) return true;
    return expr_any_child(e, mentions_type_var_child, NULL);
}

static bool mentions_type_var_child(Expr *e, void *unused) {
    (void)unused;
    return expr_mentions_type_var(e);
}

/* The operators and casts the context-free const evaluator (const_type_eval)
 * supports, and so the only interior nodes a const expression over generic
 * parameters may have. Comparisons, logical operators and `!` yield bool, so a
 * slot that must be an integer (an array size) excludes them. */
static bool const_expr_node_ok(Expr *e, bool allow_bool_ops) {
    switch (e->kind) {
    case EXPR_UNARY_PREFIX:
        return const_unary_op_supported(e->unary_prefix.op) &&
               (allow_bool_ops || e->unary_prefix.op != TOK_BANG);
    case EXPR_BINARY:
        return const_binary_op_supported(e->binary.op) &&
               (allow_bool_ops || !const_op_yields_bool(e->binary.op));
    case EXPR_CAST:
        return e->cast.target && type_fixed_int_bits(e->cast.target) != 0;
    default:
        return false;
    }
}

/* `e` itself when folding changed none of its children, else an arena copy of
 * it, which the caller points at the folded children. */
static Expr *copy_if_changed(CheckCtx *ctx, Expr *e, bool changed) {
    if (!changed) return e;
    Expr *n = arena_alloc(ctx->arena, sizeof(Expr));
    *n = *e;
    return n;
}

/* The two slots a const expression over generic parameters fills. */
typedef enum {
    CONST_SLOT_SIZE,   /* a fixed-array size: `u8[cfg.word]`, `u32['n / 32]` */
    CONST_SLOT_ARG,    /* a const generic argument: `wide<'n * 2>` */
} ConstSlot;

/* Fold `e` for a slot that needs a literal: the folded integer literal (or
 * bool literal, when `allow_bool`), or NULL. `*reported` says whether folding
 * already reported why it failed (a division by zero, a mutable binding), in
 * which case the caller adds no generic "must be a constant" message. */
static Expr *fold_to_literal(CheckCtx *ctx, Expr *e, bool allow_bool, bool *reported) {
    int errs_before = diag_error_count();
    Expr *folded = const_fold_expr(ctx, e);
    *reported = diag_error_count() != errs_before;
    if (*reported || !folded) return NULL;
    if (folded->kind == EXPR_INT_LIT || (allow_bool && folded->kind == EXPR_BOOL_LIT))
        return folded;
    return NULL;
}

/* A const expression with no generic parameter left in it, folded to a literal:
 * named module consts, i32.bits, enum counts and concrete arithmetic. */
static Expr *fold_const_leaf(CheckCtx *ctx, Expr *e, ConstSlot slot) {
    if (e->kind == EXPR_SIZE_OF || e->kind == EXPR_ALIGN_OF) {
        diag_error(e->loc, "%s is not a compile-time constant in a %s: the C compiler "
                   "decides a type's size and alignment, so fcc cannot evaluate it",
                   e->kind == EXPR_SIZE_OF ? "size_of" : "align_of",
                   slot == CONST_SLOT_ARG ? "generic argument" : "fixed array size");
        return NULL;
    }
    bool reported;
    if (slot == CONST_SLOT_ARG) {
        Expr *folded = fold_to_literal(ctx, e, true, &reported);
        if (folded) return folded;
        if (!reported)
            diag_error(e->loc, "const generic argument must be a compile-time constant");
        return NULL;
    }
    Type *t = e->type ? e->type : check_expr(ctx, e);
    if (type_is_error(t)) return NULL;
    if (!type_is_integer(t)) {
        diag_error(e->loc, "fixed array size must be an integer expression, got %s",
                   type_name(t));
        return NULL;
    }
    if (e->kind == EXPR_INT_LIT) return e;
    Expr *folded = fold_to_literal(ctx, e, false, &reported);
    if (folded) return folded;
    if (!reported)
        diag_error(e->loc, "fixed array size must be a compile-time constant");
    return NULL;
}

/* The kind of the enclosing function's generic parameter `var`, once an
 * occurrence that is evidence of kind `want` (GP_TYPE or GP_CONST) is counted:
 * a parameter no occurrence has decided yet takes `want`. A function with no
 * recorded kinds has only type parameters. -1 when `var` is not one of its
 * parameters, or there is no enclosing generic function. */
static int pin_fn_param_kind(CheckCtx *ctx, const char *var, uint8_t want) {
    Symbol *fs = ctx->active_fn_sym;
    if (!fs) return -1;
    for (int i = 0; i < fs->type_param_count; i++) {
        if (fs->type_params[i] != var) continue;
        if (!fs->param_kinds) return GP_TYPE;
        if (fs->param_kinds[i] == GP_UNKNOWN) fs->param_kinds[i] = want;
        return fs->param_kinds[i];
    }
    return -1;
}

/* The kind of `var` as a generic parameter of the declaration that owns the
 * expression being checked, once an occurrence that is evidence of kind `want`
 * is counted: the enclosing generic function's (pin_fn_param_kind), or, in a
 * type body, the struct's or union's whose member types are being walked
 * (td_params). -1 when it is neither. */
static int owner_param_kind(CheckCtx *ctx, const char *var, uint8_t want) {
    if (ctx->active_fn_sym) return pin_fn_param_kind(ctx, var, want);
    for (int i = 0; i < ctx->td_ntp; i++)
        if (ctx->td_params[i] == var) return ctx->td_kinds ? ctx->td_kinds[i] : GP_TYPE;
    return -1;
}

/* A 'x in a size: it must be a const parameter of the owning declaration. A
 * size position is const evidence. */
static Expr *classify_size_param(CheckCtx *ctx, Expr *e) {
    const char *name = e->type_var_ref.name;
    int k = owner_param_kind(ctx, name, GP_CONST);
    if (k < 0) {
        diag_error(e->loc, "%s is not a generic parameter of the enclosing declaration", name);
        return NULL;
    }
    if (k != GP_CONST) {
        diag_error(e->loc, "%s is a type parameter and cannot size a fixed array", name);
        return NULL;
    }
    e->type_var_ref.is_const_param = true;
    return e;
}

/* Normalize a const expression for `slot`: fold every parameter-free subtree
 * to a literal, check each parameter reference, and verify that what remains
 * uses only the nodes the context-free evaluator supports. Returns a tree of
 * literals, parameters and those nodes (a parameter-free result is a single
 * literal), or NULL after reporting. */
static Expr *normalize_const_tree(CheckCtx *ctx, Expr *e, ConstSlot slot) {
    if (!e) return NULL;
    bool size = slot == CONST_SLOT_SIZE;
    if (size ? !expr_mentions_type_var(e) : !expr_refs_const_param(e))
        return fold_const_leaf(ctx, e, slot);
    if (e->kind == EXPR_TYPE_VAR_REF)
        return size ? classify_size_param(ctx, e) : e;
    if (!const_expr_node_ok(e, !size)) {
        diag_error(e->loc, size
            ? "a size expression using const generic parameters may only combine "
              "integer literals, const parameters, named constants, arithmetic/bitwise "
              "operators, and fixed-width integer casts"
            : "a const generic expression may only combine integer literals, const "
              "parameters, named constants, arithmetic/bitwise operators, and "
              "fixed-width integer casts");
        return NULL;
    }
    switch (e->kind) {
    case EXPR_UNARY_PREFIX: {
        Expr *op = normalize_const_tree(ctx, e->unary_prefix.operand, slot);
        if (!op) return NULL;
        Expr *n = copy_if_changed(ctx, e, op != e->unary_prefix.operand);
        n->unary_prefix.operand = op;
        return n;
    }
    case EXPR_BINARY: {
        Expr *l = normalize_const_tree(ctx, e->binary.left, slot);
        Expr *r = normalize_const_tree(ctx, e->binary.right, slot);
        if (!l || !r) return NULL;
        Expr *n = copy_if_changed(ctx, e, l != e->binary.left || r != e->binary.right);
        n->binary.left = l;
        n->binary.right = r;
        return n;
    }
    default: {   /* EXPR_CAST */
        Expr *op = normalize_const_tree(ctx, e->cast.operand, slot);
        if (!op) return NULL;
        Expr *n = copy_if_changed(ctx, e, op != e->cast.operand);
        n->cast.operand = op;
        return n;
    }
    }
}

/* A string literal's decoded byte count is a slice's len, so it obeys the
 * length rule. Escapes only shrink a literal, so its source length gates the
 * decode. */
static void check_string_lit_length(const char *value, int length, SrcLoc loc) {
    if ((int64_t)length <= fc_len_max()) return;
    char *msg = static_length_error("string literal length",
                                    decode_str_lit(value, length, NULL), false);
    if (msg) {
        diag_error(loc, "%s", msg);
        free(msg);
    }
}

/* Report static_length_error for a fixed array's size at `loc`; false after
 * reporting, when the size is left at 1 (types are shared, so a later walk
 * must not report it again). */
static bool check_fixed_array_size(Type *t, SrcLoc loc) {
    char *msg = static_length_error("fixed array size", t->fixed_array.size, true);
    if (!msg) return true;
    diag_error(loc, "%s", msg);
    free(msg);
    t->fixed_array.size = 1;
    return false;
}

/* Resolve a TYPE_FIXED_ARRAY's symbolic size in place: normalize the size
 * expression, fold it to a concrete positive `size` when no const params
 * remain, and keep the normalized symbolic form otherwise. In-place because
 * decl field types are shared (pass1's Symbol.type aliases the decl's field
 * Type objects); every alias must see the fold. Returns false after reporting
 * on failure. */
static bool resolve_size_ref_inplace(CheckCtx *ctx, Type *t, SrcLoc loc) {
    Type *sr = t->fixed_array.size_ref;
    if (!sr) {
        /* Plain literal size (`u8[40000]`): already folded at parse. */
        return check_fixed_array_size(t, loc);
    }
    if (sr->kind == TYPE_TYPE_VAR) return true;   /* bare 'n: kind-checked by inference */
    if (sr->kind == TYPE_CONST_INT) {
        t->fixed_array.size = sr->const_int.value;
        t->fixed_array.size_ref = NULL;
    } else if (sr->kind == TYPE_CONST_EXPR) {
        SrcLoc saved = ctx->type_loc;
        if (sr->const_expr.expr) ctx->type_loc = sr->const_expr.expr->loc;
        Expr *norm = normalize_const_tree(ctx, sr->const_expr.expr, CONST_SLOT_SIZE);
        ctx->type_loc = saved;
        if (!norm) {
            t->fixed_array.size = 1;   /* poison-to-valid (see the !sr branch) */
            t->fixed_array.size_ref = NULL;
            return false;
        }
        if (norm->kind == EXPR_INT_LIT) {
            t->fixed_array.size = (int64_t)norm->int_lit.value;
            t->fixed_array.size_ref = NULL;
        } else {
            sr->const_expr.expr = norm;
            return true;
        }
    }
    return check_fixed_array_size(t, loc);
}

/* Check a const-generic argument expression ('n * 2, block_bits + 1, -4).
 * Returns TYPE_CONST_INT when fully concrete, a normalized TYPE_CONST_EXPR
 * when it uses const params, or TYPE_ERROR (reported) when ill-formed. */
static Type *check_const_type_expr(CheckCtx *ctx, Expr *e) {
    Type *t = check_expr(ctx, e);
    if (type_is_error(t)) return type_error();
    if (!type_is_integer(t)) {
        diag_error(e->loc, "const generic argument must be an integer expression, got %s",
                   type_name(t));
        return type_error();
    }
    Expr *norm = normalize_const_tree(ctx, e, CONST_SLOT_ARG);
    if (!norm) return type_error();
    if (norm->kind == EXPR_INT_LIT)
        return type_const_int(ctx->arena, (int64_t)norm->int_lit.value);
    return type_const_expr(ctx->arena, norm);
}

/* Rebuild a flattened dotted name (`gfx.mode.count`) as the expression tree the
 * parser would have produced for it: EXPR_IDENT with an EXPR_FIELD per
 * component. The type-argument slot keeps such a name as a TYPE_STUB (it may
 * still be a module-qualified type), so the value reading has to be recovered
 * here when pass2 settles on it. */
static Expr *dotted_name_expr(CheckCtx *ctx, const char *name, SrcLoc loc) {
    Expr *e = NULL;
    for (const char *seg = name;;) {
        const char *dot = strchr(seg, '.');
        int len = dot ? (int)(dot - seg) : (int)strlen(seg);
        const char *part = intern(ctx->intern, seg, len);
        Expr *n = arena_alloc(ctx->arena, sizeof(Expr));
        n->loc = loc;
        if (!e) {
            n->kind = EXPR_IDENT;
            n->ident.name = part;
        } else {
            n->kind = EXPR_FIELD;
            n->field.object = e;
            n->field.name = part;
            n->field.name_loc = loc;
        }
        e = n;
        if (!dot) return e;
        seg = dot + 1;
    }
}

/* Flatten a chain of EXPR_FIELD over an EXPR_IDENT back into the dotted name
 * (`gfx.mode.count`), the inverse of dotted_name_expr above. Returns NULL for
 * any other shape (a field access on a call, an index, a deref), which cannot
 * be a module-qualified type name. Sized to the result: identifiers are
 * unbounded, and a truncated name would resolve to the wrong symbol.
 *
 * Purely syntactic: callers run before the chain is type-checked, so none of
 * pass2's EXPR_FIELD annotations (is_variant_constructor and friends) are set
 * yet. Whether the flattened name denotes anything is for the caller to ask
 * the symbol table. */
static const char *expr_dotted_name(CheckCtx *ctx, Expr *e) {
    int n = 0;
    for (Expr *w = e; w->kind == EXPR_FIELD; w = w->field.object) n++;
    if (n == 0) return NULL;
    Expr *base = e;
    while (base->kind == EXPR_FIELD) base = base->field.object;
    if (base->kind != EXPR_IDENT) return NULL;

    const char **segs = arena_alloc(ctx->arena, sizeof(const char *) * (size_t)(n + 1));
    segs[0] = base->ident.name;
    int i = n;
    for (Expr *w = e; w->kind == EXPR_FIELD; w = w->field.object)
        segs[i--] = w->field.name;

    size_t len = 0;
    for (i = 0; i <= n; i++) len += strlen(segs[i]) + 1; /* + '.' or NUL */
    char *buf = arena_alloc(ctx->arena, len);
    size_t at = 0;
    for (i = 0; i <= n; i++) {
        if (i) buf[at++] = '.';
        size_t sl = strlen(segs[i]);
        memcpy(buf + at, segs[i], sl);
        at += sl;
    }
    buf[at] = '\0';
    return buf;
}

/* A dotted name in a const-argument slot may denote a type property rather
 * than a named constant: an enum's variant count (`dir.count`,
 * `gfx.mode.count`) or a built-in type's `bits`/`min`/`max` (`i32.bits`). These
 * are compile-time integers that fold through the same const machinery a
 * fixed-array size slot uses (`u8[dir.count]`); the two slots share one
 * constant-expression grammar. The parser has to leave a dotted name reading
 * as a type (`m.point` is one), so the reading is settled here: commit only
 * once the prefix is known to name a type, then hand the rebuilt expression to
 * the ordinary const path, which owns every property and folding rule.
 * Returns NULL when the prefix names no type (caller falls back to the type
 * reading). */
static Type *try_type_property_const_arg(CheckCtx *ctx, const char *name, SrcLoc loc) {
    const char *last_dot = strrchr(name, '.');
    if (!last_dot || last_dot == name) return NULL;
    const char *prefix = intern(ctx->intern, name, (int)(last_dot - name));
    bool prefix_is_type = type_from_name(prefix, (int)strlen(prefix)) != NULL;
    if (!prefix_is_type) {
        Symbol *s = strchr(prefix, '.') ? resolve_dotted_name(ctx, prefix)
                                        : resolve_symbol(ctx, prefix);
        prefix_is_type = s && s->kind == DECL_ENUM;
    }
    if (!prefix_is_type) return NULL;
    return check_const_type_expr(ctx, dotted_name_expr(ctx, name, loc));
}

/* Try to interpret a bare name used where a const argument is expected
 * (wide<block_bits>) as a foldable named constant. Returns NULL silently when
 * the name doesn't resolve to a value at all (caller falls back to type
 * resolution and the kind gate reports). A name that does resolve to a value
 * but doesn't fold is reported here: the writer meant a constant, so the
 * kind gate's "a type argument was given" would blame the wrong category. */
static Type *try_named_const_arg(CheckCtx *ctx, const char *name, SrcLoc loc) {
    /* A block-local (param, let, loop var) is a runtime value; resolving it
     * as a type below would misreport the category. */
    if (!strchr(name, '.')) {
        bool is_global = false;
        if (scope_lookup_capture(ctx->scope, name, NULL, NULL, NULL,
                                 &is_global, NULL, NULL) && !is_global) {
            diag_error(loc,
                "'%s' is not a compile-time constant; a const generic argument "
                "must be an integer literal, a const parameter, or a constant "
                "(a 'let' outside a function)", name);
            return type_error();
        }
    }
    Symbol *s = strchr(name, '.') ? resolve_dotted_name(ctx, name)
                                  : resolve_symbol(ctx, name);
    if (!s || s->kind != DECL_LET || !s->decl)
        return try_type_property_const_arg(ctx, name, loc);
    if (reject_hidden_name(ctx, name, loc)) return type_error();
    Expr *ref = arena_alloc(ctx->arena, sizeof(Expr));
    ref->kind = EXPR_IDENT;
    ref->loc = loc;
    ref->ident.name = name;
    ref->ident.resolved_sym = s;
    int errs_before = diag_error_count();
    Expr *folded = const_fold_expr(ctx, ref);
    if (!folded || folded->kind != EXPR_INT_LIT) {
        if (diag_error_count() == errs_before)
            diag_error(loc,
                "'%s' is not a compile-time constant; a const generic argument "
                "must be an integer literal, a const parameter, or a constant "
                "(a 'let' outside a function)", name);
        return type_error();
    }
    return type_const_int(ctx->arena, (int64_t)folded->int_lit.value);
}

/* Resolve one generic argument against its parameter's kind. */
static Type *resolve_generic_arg(CheckCtx *ctx, Type *raw, uint8_t want, SrcLoc loc) {
    if (!raw) return type_error();
    if (raw->kind == TYPE_CONST_INT || raw->kind == TYPE_TYPE_VAR) return raw;
    if (raw->kind == TYPE_CONST_EXPR)
        return check_const_type_expr(ctx, raw->const_expr.expr);
    if (want == GP_CONST && raw->kind == TYPE_STUB && raw->stub.type_arg_count == 0) {
        Type *c = try_named_const_arg(ctx, raw->stub.name, loc);
        if (c) return c;
    }
    return resolve_type(ctx, raw);
}

/* ---- static_assert in type bodies ----
 *
 * A struct/union static_assert is an instantiation predicate over the type's
 * const generic params, evaluated context-free in mono_register (which sees
 * every instance once). The condition is therefore restricted to the const
 * evaluator's node set: const params, integer/bool literals,
 * arithmetic/bitwise/comparison/logical operators, and fixed-width integer
 * casts. No calls and no named references: compile-time evaluation may decide
 * whether an instance exists, never what it contains. This walk validates the
 * shape once, up front, and stamps is_const_param on the param references. */
static bool sa_shape_check(Expr *e, const char *owner_name,
                           const char **params, uint8_t *kinds, int ntp) {
    if (!e) return false;
    switch (e->kind) {
    case EXPR_INT_LIT:
    case EXPR_BOOL_LIT:
        return true;
    case EXPR_TYPE_VAR_REF: {
        for (int i = 0; i < ntp; i++) {
            if (params[i] != e->type_var_ref.name) continue;
            if (kinds && kinds[i] == GP_CONST) {
                e->type_var_ref.is_const_param = true;
                return true;
            }
            diag_error(e->loc,
                "static_assert may only reference const parameters; %s is a type parameter of '%s'",
                e->type_var_ref.name, owner_name);
            return false;
        }
        diag_error(e->loc, "%s is not a generic parameter of '%s'",
                   e->type_var_ref.name, owner_name);
        return false;
    }
    default: break;
    }
    if (const_expr_node_ok(e, true)) {
        switch (e->kind) {
        case EXPR_UNARY_PREFIX:
            return sa_shape_check(e->unary_prefix.operand, owner_name, params, kinds, ntp);
        case EXPR_BINARY:
            return sa_shape_check(e->binary.left, owner_name, params, kinds, ntp) &&
                   sa_shape_check(e->binary.right, owner_name, params, kinds, ntp);
        default:   /* EXPR_CAST */
            return sa_shape_check(e->cast.operand, owner_name, params, kinds, ntp);
        }
    }
    diag_error(e->loc,
        "static_assert in a type body may only use const parameters, integer/bool "
        "literals, operators, and fixed-width integer casts (no calls or named references)");
    return false;
}

/* Validate every struct/union static_assert in a decl tree (recursing into
 * modules). Run once at pass2 entry, before any instantiation can reach
 * mono_register. */
static void sa_validate_decls(Decl **decls, int count) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        if (d->kind == DECL_MODULE) {
            sa_validate_decls(d->module.decls, d->module.decl_count);
            continue;
        }
        StaticAssert *sas = NULL;
        int n = 0;
        const char *owner = NULL;
        const char **params = NULL;
        uint8_t *kinds = NULL;
        int ntp = 0;
        if (d->kind == DECL_STRUCT) {
            sas = d->struc.static_asserts; n = d->struc.static_assert_count;
            owner = d->struc.name; params = (const char **)d->struc.type_params;
            kinds = d->struc.param_kinds; ntp = d->struc.type_param_count;
        } else if (d->kind == DECL_UNION) {
            sas = d->unio.static_asserts; n = d->unio.static_assert_count;
            owner = d->unio.name; params = (const char **)d->unio.type_params;
            kinds = d->unio.param_kinds; ntp = d->unio.type_param_count;
        }
        for (int j = 0; j < n; j++) {
            if (!sa_shape_check(sas[j].cond, sas[j].owner ? sas[j].owner : owner,
                                params, kinds, ntp))
                continue;
            /* A fully concrete condition (no const params; always the case
             * in a non-generic type, which is never monomorphized and would
             * otherwise never be judged) is judged once, here. */
            if (expr_mentions_type_var(sas[j].cond)) continue;
            Type wrapper = {0};
            wrapper.kind = TYPE_CONST_EXPR;
            wrapper.const_expr.expr = sas[j].cond;
            int64_t v;
            if (const_type_eval(&wrapper, NULL, NULL, 0, &v)) {
                sas[j].judged = true;
                if (v == 0)
                    diag_error(sas[j].loc, "static assertion failed in '%s': %s",
                               sas[j].owner ? sas[j].owner : owner, sas[j].msg);
            } else {
                SrcLoc eloc = {0};
                const char *emsg = const_eval_take_error(&eloc);
                sas[j].judged = true;
                diag_error((emsg && eloc.filename) ? eloc : sas[j].loc,
                    "%s (in static_assert of '%s')",
                    emsg ? emsg : "could not evaluate static_assert condition",
                    sas[j].owner ? sas[j].owner : owner);
            }
        }
    }
}

typedef struct InstFrame InstFrame;
static void gen_inst_diag(const InstFrame *frame, SrcLoc err_loc, const char *fmt, ...);

/* The generic instances one size check enters. A type can hold itself
 * through a pointer, so the walk stops at an instance it has entered. A
 * family of instances may run far (`a<'n>` holding `b<'n * 2>*`, which holds
 * `a<'n * 2>*`, takes 65 steps to come round) or never close (`'n + 1`); the
 * walk stops at an instance whose template is twice on its path already, so
 * it never runs on with such a family, and monomorphization checks the sizes
 * of the instances past that (check_instance_sizes) and rejects a family that
 * never closes. It also stops after INST_SIZE_WALK_MAX instances, and, as
 * mono_register does, once any error has been reported. */
enum { INST_SIZE_WALK_MAX = 2048 };
typedef struct {
    SymbolTable *symtab;
    Arena *arena;
    char **names;           /* instances entered, by name */
    int count, cap;
    Symbol **path;          /* templates of the instances being entered */
    int depth, path_cap;
} InstSizeWalk;

static bool check_inst_sizes_frame(Type *t, const InstFrame *frame, SrcLoc loc,
                                   InstSizeWalk *w);

/* The instance a concrete generic stub names (`d: cbox<0>` in an instance of
 * `struct s = d: cbox<'n - 'n>`). Only monomorphization makes it, from the
 * instance holding the stub, so its sizes are checked with that instance:
 * nothing checks them later. */
static bool check_stub_instance_sizes(Type *t, const InstFrame *frame, SrcLoc loc,
                                      InstSizeWalk *w) {
    if (t->stub.type_arg_count == 0 || type_contains_type_var(t) ||
        diag_error_count() > 0)
        return true;
    Symbol *sym = symtab_lookup(w->symtab, t->stub.name);
    if (!sym || (sym->kind != DECL_STRUCT && sym->kind != DECL_UNION) ||
        !sym->is_generic || !sym->type || sym->type_param_count != t->stub.type_arg_count)
        return true;
    int on_path = 0;
    for (int i = 0; i < w->depth; i++)
        if (w->path[i] == sym) on_path++;
    if (on_path >= 2) return true;
    char *name = mangle_type_name(t);
    for (int i = 0; i < w->count; i++) {
        if (strcmp(w->names[i], name) == 0) {
            free(name);
            return true;
        }
    }
    if (w->count >= INST_SIZE_WALK_MAX) {
        free(name);
        return true;
    }
    DA_APPEND(w->names, w->count, w->cap, name);
    Type *inst = type_substitute(w->arena, sym->type, sym->type_params,
                                 t->stub.type_args, t->stub.type_arg_count);
    SrcLoc eloc = {0};
    const char *emsg = const_eval_take_error(&eloc);
    if (emsg) {
        gen_inst_diag(frame, eloc.filename ? eloc : loc, "%s (in '%s')", emsg, type_name(t));
        return false;
    }
    DA_APPEND(w->path, w->depth, w->path_cap, sym);
    bool ok = check_inst_sizes_frame(inst, frame, loc, w);
    w->depth--;
    return ok;
}

/* Validate a fully-substituted (concrete) instance type: every fixed array must
 * have folded to a positive size that fits --len-repr, and void, which a type
 * argument may be, must not stand where a value type is needed.
 * Recurses through value constructors, the instance's own fields/payloads,
 * and the instances its fields name (check_stub_instance_sizes). Reports
 * (through gen_inst_diag: the instantiation chain when there is one, else at
 * `loc` directly) and returns false on the first violation. */
static bool check_inst_sizes_frame(Type *t, const InstFrame *frame, SrcLoc loc,
                                   InstSizeWalk *w) {
    if (!t) return true;
    char *misuse = type_void_misuse(t);
    if (misuse) {
        gen_inst_diag(frame, loc, "%s", misuse);
        free(misuse);
        return false;
    }
    switch (t->kind) {
    case TYPE_FIXED_ARRAY: {
        int64_t sz;
        char *msg = type_fixed_array_size(t, &sz)
            ? static_length_error("fixed array size", sz, true) : NULL;
        if (msg) {
            gen_inst_diag(frame, loc, "%s (in '%s')", msg, type_name(t));
            free(msg);
            return false;
        }
        return check_inst_sizes_frame(t->fixed_array.elem, frame, loc, w);
    }
    case TYPE_POINTER: return check_inst_sizes_frame(t->pointer.pointee, frame, loc, w);
    case TYPE_SLICE:   return check_inst_sizes_frame(t->slice.elem, frame, loc, w);
    case TYPE_OPTION:  return check_inst_sizes_frame(t->option.inner, frame, loc, w);
    case TYPE_RESULT:  return check_inst_sizes_frame(t->result.inner, frame, loc, w);
    case TYPE_STRUCT:
        for (int i = 0; i < t->struc.field_count; i++)
            if (!check_inst_sizes_frame(t->struc.fields[i].type, frame, loc, w)) return false;
        return true;
    case TYPE_UNION:
        for (int i = 0; i < t->unio.variant_count; i++)
            if (!check_inst_sizes_frame(t->unio.variants[i].payload, frame, loc, w)) return false;
        return true;
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            if (!check_inst_sizes_frame(t->func.param_types[i], frame, loc, w)) return false;
        return check_inst_sizes_frame(t->func.return_type, frame, loc, w);
    case TYPE_STUB:
        return check_stub_instance_sizes(t, frame, loc, w);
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
    return true;
}

/* check_inst_sizes_frame with a walk of its own, which it frees. */
static bool check_inst_sizes_in(SymbolTable *symtab, Arena *arena, Type *t,
                                const InstFrame *frame, SrcLoc loc) {
    InstSizeWalk w = { .symtab = symtab, .arena = arena };
    bool ok = check_inst_sizes_frame(t, frame, loc, &w);
    for (int i = 0; i < w.count; i++) free(w.names[i]);
    free(w.names);
    free(w.path);
    return ok;
}

static bool check_inst_sizes(CheckCtx *ctx, Type *t, SrcLoc loc) {
    return check_inst_sizes_in(ctx->symtab, ctx->arena, t, NULL, loc);
}

/* Register the instance of generic struct or union `sym` at `args` (its C name
 * built from `base`, in namespace `ns`) and name `inst` for it: `inst` is the
 * template with the arguments substituted, owned by the caller (often the
 * expression's own type). A new instance entry gets a private deep copy as its
 * concrete type, so the renaming monomorphization later does inside it
 * (mono_finalize_types) cannot reach the caller's type. Returns the
 * instance name. */
static const char *register_aggregate_instance(CheckCtx *ctx, Symbol *sym, const char *base,
                                               const char *ns, Type **args, int n, Type *inst) {
    const char *mangled = mono_register(ctx->mono_table, ctx->arena, ctx->intern, base, ns,
                                        args, n, sym->decl, sym->kind, sym->type_params,
                                        sym->type_param_count);
    if (inst->kind == TYPE_STRUCT) inst->struc.name = mangled;
    else if (inst->kind == TYPE_UNION) inst->unio.name = mangled;
    MonoInstance *mi = mono_find(ctx->mono_table, mangled);
    if (mi && !mi->concrete_type) mi->concrete_type = type_deep_copy(ctx->arena, inst);
    return mangled;
}

/* Check if any type binding still contains unresolved type variables */
static bool bindings_contain_type_vars(Type **bindings, int count) {
    for (int i = 0; i < count; i++)
        if (type_contains_type_var(bindings[i])) return true;
    return false;
}

/* ---- Instantiation from written generic arguments ----
 *
 * Every spelling that names an instance with written arguments goes through
 * here: `box<i32>` in a type, `maybe<i32>.nothing`, `m.maybe<i32>.got(x)`,
 * `f<u8>(...)`. A struct literal infers its arguments instead, then joins at
 * instantiate_aggregate. */

/* A generic argument that is a type variable of the enclosing function sits
 * in a slot of kind `want`, which is evidence for that variable's own kind
 * (wide<'n> in a body pins the enclosing 'n to a constant). Returns false
 * after reporting a variable used as both. */
static bool note_type_var_kind(CheckCtx *ctx, const char *var, uint8_t want, SrcLoc loc) {
    Symbol *fs = ctx->active_fn_sym;
    if (!fs || !fs->param_kinds || want == GP_UNKNOWN) return true;
    int k = pin_fn_param_kind(ctx, var, want);
    if (k >= 0 && k != want) {
        diag_error(loc, "generic parameter %s is used both as a type and as a constant", var);
        return false;
    }
    return true;
}

/* The kind gate: each argument must match its parameter's kind (type or
 * constant). A parameter with no recorded kind is a type parameter, and a
 * GP_UNKNOWN one (no occurrence decides its kind) takes either. Returns false
 * after reporting. */
static bool check_generic_arg_kinds(CheckCtx *ctx, const char *owner, const char **params,
                                    const uint8_t *kinds, Type **args, int n, SrcLoc loc) {
    for (int i = 0; i < n; i++) {
        uint8_t want = kinds ? kinds[i] : GP_TYPE;
        Type *arg = args[i];
        if (arg->kind == TYPE_TYPE_VAR) {
            if (!note_type_var_kind(ctx, arg->type_var.name, want, loc)) return false;
            continue;
        }
        if (want == GP_CONST && !type_is_const_arg(arg)) {
            diag_error(loc, "parameter %s of '%s' is a constant, but a type argument was given (%s)",
                       params[i], owner, type_name(arg));
            return false;
        }
        if (want == GP_TYPE && type_is_const_arg(arg)) {
            diag_error(loc, "parameter %s of '%s' is a type, but a constant argument was given (%s)",
                       params[i], owner, type_name(arg));
            return false;
        }
    }
    return true;
}

/* Resolve the `n` arguments written for generic `owner`, each against its
 * parameter's kind, and apply the kind gate. The caller has checked the count.
 * Returns NULL after reporting. */
static Type **resolve_generic_args(CheckCtx *ctx, const char *owner, const char **params,
                                   const uint8_t *kinds, Type **raw, int n, SrcLoc loc) {
    Type **args = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)(n > 0 ? n : 1));
    for (int i = 0; i < n; i++) {
        args[i] = resolve_generic_arg(ctx, raw[i], kinds ? kinds[i] : GP_TYPE, loc);
        if (type_is_error(args[i])) return NULL;
    }
    return check_generic_arg_kinds(ctx, owner, params, kinds, args, n, loc) ? args : NULL;
}

/* The instance of generic struct or union `sym` at resolved arguments `args`:
 * the template with the arguments substituted, carrying them as its type_args.
 * An instance whose arguments are all concrete is size-checked and registered
 * for monomorphization. `display` names the type in diagnostics. Returns the
 * error type after reporting. */
static Type *instantiate_aggregate(CheckCtx *ctx, Symbol *sym, const char *display,
                                   Type **args, int n, SrcLoc loc) {
    Type *inst = type_substitute(ctx->arena, sym->type, sym->type_params, args, n);
    /* A const-generic size expression can fail to evaluate (division by zero). */
    SrcLoc eloc = {0};
    const char *emsg = const_eval_take_error(&eloc);
    if (emsg) {
        char *name = type_inst_display(display, args, n);
        diag_error(eloc.filename ? eloc : loc, "%s (in instantiation of '%s')", emsg, name);
        free(name);
        return type_error();
    }
    if (inst == sym->type) inst = type_copy(ctx->arena, sym->type);
    if (inst->kind == TYPE_STRUCT) {
        inst->struc.type_args = args;
        inst->struc.type_arg_count = n;
    } else if (inst->kind == TYPE_UNION) {
        inst->unio.type_args = args;
        inst->unio.type_arg_count = n;
    }
    if (bindings_contain_type_vars(args, n)) return inst;
    if (!check_inst_sizes(ctx, inst, loc)) return type_error();
    /* The canonical C name already includes the module/namespace prefix. */
    const char *base = sym->type->kind == TYPE_STRUCT ? sym->type->struc.name
                                                      : sym->type->unio.name;
    register_aggregate_instance(ctx, sym, base, NULL, args, n, inst);
    return inst;
}

/* Instantiate generic struct or union `sym` at the `n` arguments written for
 * it. Returns the error type after reporting. */
static Type *instantiate_written(CheckCtx *ctx, Symbol *sym, const char *display,
                                 Type **raw, int n, SrcLoc loc) {
    if (n != sym->type_param_count) {
        diag_error(loc, "wrong number of generic arguments for '%s': expected %d, got %d",
                   display, sym->type_param_count, n);
        return type_error();
    }
    Type **args = resolve_generic_args(ctx, display, sym->type_params, sym->param_kinds,
                                       raw, n, loc);
    return args ? instantiate_aggregate(ctx, sym, display, args, n, loc) : type_error();
}

static const char *type_not_in_c(CheckCtx *ctx, Type *t);

/* Whether each type in the signature of `t`, if a C function pointer type, is
 * one C has. Reports the first that is not. */
static bool check_c_func_type(CheckCtx *ctx, Type *t) {
    if (t->kind != TYPE_C_FUNC) return true;
    for (int i = 0; i <= t->func.param_count; i++) {
        bool is_ret = i == t->func.param_count;
        Type *pt = is_ret ? t->func.return_type : t->func.param_types[i];
        if (type_is_error(pt)) return false;
        const char *why = type_contains_type_var(pt)
            ? "C has no generics; write the type C has there, or any* for a void*"
            : type_not_in_c(ctx, pt);
        if (!why) continue;
        if (is_ret)
            diag_error(ctx->type_loc, "a C function pointer cannot return '%s': %s",
                       type_name(pt), why);
        else
            diag_error(ctx->type_loc, "a C function pointer's parameter %d cannot have "
                       "type '%s': %s", i + 1, type_name(pt), why);
        return false;
    }
    return true;
}

/* Instantiate each generic type a field or payload type names (`kids:
 * box<i64>`, `next: list<'a>*`), judged as the same type written anywhere else
 * is. The field keeps its stub, so a type can refer to itself; but a concrete
 * instance is registered here, since a struct holding one may be all that
 * names it. Field types are canonicalized first (canonicalize_field_stubs),
 * so the name resolves from any scope, and their constant arguments folded
 * (normalize_type_sizes), so the stub names the instance registered. */
static void instantiate_field_type(CheckCtx *ctx, Type *t) {
    if (!t) return;
    switch (t->kind) {
    case TYPE_POINTER:     instantiate_field_type(ctx, t->pointer.pointee); return;
    case TYPE_OPTION:      instantiate_field_type(ctx, t->option.inner); return;
    case TYPE_RESULT:      instantiate_field_type(ctx, t->result.inner); return;
    case TYPE_SLICE:       instantiate_field_type(ctx, t->slice.elem); return;
    case TYPE_FIXED_ARRAY: instantiate_field_type(ctx, t->fixed_array.elem); return;
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            instantiate_field_type(ctx, t->func.param_types[i]);
        instantiate_field_type(ctx, t->func.return_type);
        check_c_func_type(ctx, t);
        return;
    case TYPE_STRUCT:
        if (t->struc.is_tuple)
            for (int i = 0; i < t->struc.field_count; i++)
                instantiate_field_type(ctx, t->struc.fields[i].type);
        return;
    case TYPE_STUB: {
        if (t->stub.type_arg_count == 0) return;
        Symbol *sym = resolve_type_symbol(ctx, t->stub.name);
        if (!sym || !sym->type || !sym->is_generic || sym->type_param_count <= 0) return;
        /* The arguments are resolved as generic arguments, so an instance
         * among them (box<box<i64>>) is instantiated too. */
        instantiate_written(ctx, sym,
            t->stub.qualified_name ? t->stub.qualified_name : t->stub.name,
            t->stub.type_args, t->stub.type_arg_count, ctx->type_loc);
        return;
    }
    CASE_TYPE_PRIMITIVES:
    case TYPE_UNION:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        return;
    }
}

/* Tuple type `t` with each element resolved by `resolve`. A concrete one is
 * registered as a synthesized struct, for codegen; one that still holds type
 * variables is left for monomorphization. */
static Type *resolve_tuple(CheckCtx *ctx, Type *t, Type *(*resolve)(CheckCtx *, Type *)) {
    int n = t->struc.field_count;
    bool changed = false, generic = false;
    Type **elems = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)(n > 0 ? n : 1));
    for (int i = 0; i < n; i++) {
        elems[i] = resolve(ctx, t->struc.fields[i].type);
        if (elems[i] != t->struc.fields[i].type) changed = true;
        if (type_contains_type_var(elems[i])) generic = true;
    }
    Type *tup = changed ? type_tuple(ctx->arena, elems, n) : t;
    if (generic) {
        tup->struc.name = tuple_canonical_name(ctx->intern, tup->struc.fields, n);
        tup->struc.qualified_name = tup->struc.name;
    } else {
        register_concrete_tuple(ctx, tup);
    }
    return tup;
}

static Type *resolve_type(CheckCtx *ctx, Type *t) {
    diag_stack_check_here();
    if (!t || t->kind == TYPE_ERROR) return t;

    /* A type variable in a type position is a type: evidence that pins a
     * function's prefix variable of still-unknown kind (a generic argument
     * slot records its own kind instead; see resolve_generic_arg). */
    if (t->kind == TYPE_TYPE_VAR) {
        if (!note_type_var_kind(ctx, t->type_var.name, GP_TYPE, ctx->type_loc))
            return type_error();
        return t;
    }

    /* type_eq compares tuples structurally, so one that is still generic
     * unifies correctly. */
    if (t->kind == TYPE_STRUCT && t->struc.is_tuple) return resolve_tuple(ctx, t, resolve_type);

    /* Recurse into compound types */
    if (t->kind == TYPE_POINTER) {
        Type *inner = resolve_type(ctx, t->pointer.pointee);
        if (inner != t->pointer.pointee) {
            Type *r = type_pointer(ctx->arena, inner);
            if (t->is_const) r = type_make_const(ctx->arena, r);
            return r;
        }
        return t;
    }
    if (t->kind == TYPE_OPTION) {
        Type *inner = resolve_type(ctx, t->option.inner);
        if (inner != t->option.inner) return type_option(ctx->arena, inner);
        return t;
    }
    if (t->kind == TYPE_RESULT) {
        Type *inner = resolve_type(ctx, t->result.inner);
        if (inner != t->result.inner) return type_result(ctx->arena, inner);
        return t;
    }
    if (t->kind == TYPE_SLICE) {
        Type *inner = resolve_type(ctx, t->slice.elem);
        if (inner != t->slice.elem) {
            Type *r = type_slice(ctx->arena, inner);
            if (t->is_const) r = type_make_const(ctx->arena, r);
            return r;
        }
        return t;
    }
    if (t->kind == TYPE_FIXED_ARRAY) {
        Type *inner = resolve_type(ctx, t->fixed_array.elem);
        if (t->fixed_array.size_ref) {
            /* Normalize + fold the size: a concrete expression (u8[4 * 2],
             * u8[cfg.word]) must fold to a positive size here, because a
             * non-generic context is never instantiated and nothing later
             * would fold it.
             * A size over const params keeps its normalized symbolic form;
             * instantiation folds it. */
            if (!resolve_size_ref_inplace(ctx, t, ctx->type_loc))
                return type_error();
            if (t->fixed_array.size_ref) {   /* still symbolic */
                if (inner != t->fixed_array.elem)
                    return type_fixed_array_sym(ctx->arena, inner, t->fixed_array.size_ref);
                return t;
            }
        }
        if (inner != t->fixed_array.elem)
            return type_fixed_array(ctx->arena, inner, t->fixed_array.size);
        return t;
    }
    if (t->kind == TYPE_FUNC || t->kind == TYPE_C_FUNC) {
        bool changed = false;
        Type **params = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)t->func.param_count);
        for (int i = 0; i < t->func.param_count; i++) {
            params[i] = resolve_type(ctx, t->func.param_types[i]);
            if (params[i] != t->func.param_types[i]) changed = true;
        }
        Type *ret = resolve_type(ctx, t->func.return_type);
        if (ret != t->func.return_type) changed = true;
        if (!check_c_func_type(ctx, t)) return type_error();
        if (!changed) return t;
        Type *nf = arena_alloc(ctx->arena, sizeof(Type));
        *nf = *t;
        nf->func.param_types = params;
        nf->func.return_type = ret;
        return nf;
    }

    if (t->kind == TYPE_STUB && t->stub.name) {
        if (reject_hidden_name(ctx, t->stub.name, ctx->type_loc)) return type_error();
        Symbol *sym = resolve_type_symbol(ctx, t->stub.name);
        if (!sym)
            sym = resolve_symbol(ctx, t->stub.name);
        if (sym && sym->type) {
            /* A stub with type args (box<i32>) names an instance. */
            if (t->stub.type_arg_count > 0 && sym->is_generic && sym->type_param_count > 0)
                return instantiate_written(ctx, sym,
                    t->stub.qualified_name ? t->stub.qualified_name : t->stub.name,
                    t->stub.type_args, t->stub.type_arg_count, ctx->type_loc);
            const char *disp = t->stub.qualified_name ? t->stub.qualified_name
                                                      : t->stub.name;
            if (reject_bare_generic_type(sym, disp, t->stub.type_arg_count, ctx->type_loc) ||
                reject_args_on_plain_type(sym, disp, t->stub.type_arg_count, ctx->type_loc))
                return type_error();
            return sym->type;
        }
        /* Stub matched no struct, union, or other symbol: an unknown type.
         * A concrete unknown name (no type variables) would otherwise leak
         * into the generated C and fail the C compile, so report it here.
         * Stubs that still contain type variables are generic templates
         * resolved later at monomorphization, so leave them. */
        if (!type_contains_type_var(t)) {
            diag_error(ctx->type_loc, "unknown type name '%s'", t->stub.name);
            return type_error();
        }
    }
    return t;
}

/* Check that an integer literal value fits in its target type.
 * The value is stored as uint64_t; for signed types we check the
 * bit pattern against the type's range. Negative literals are
 * represented as the two's-complement uint64_t (e.g. -1 is 0xFFFF...);
 * `negative` says the literal was written with a leading minus (negation
 * folding and negative patterns pass it). If the parser flagged the literal as out-of-range (strtoull saturated
 * to ULLONG_MAX), report that first since the stored value is meaningless.
 * Returns false after reporting. */
static bool check_int_literal_range(uint64_t value, Type *type, SrcLoc loc,
                                    bool out_of_range, bool negative) {
    if (out_of_range) {
        diag_error(loc, "integer literal exceeds 64-bit unsigned range (max 18446744073709551615)");
        return false;
    }
    /* A literal written with a leading minus can never fit an unsigned type.
     * `value` holds its two's-complement bit pattern, so report the original
     * negative value rather than the (huge, misleading) bit pattern. */
    if (negative && type_is_unsigned(type)) {
        const char *range = type->kind == TYPE_UINT8  ? " (0..255)"
                          : type->kind == TYPE_UINT16 ? " (0..65535)"
                          : type->kind == TYPE_UINT32 ? " (0..4294967295)"
                          : type->kind == TYPE_UINT64 ? " (0..18446744073709551615)"
                          : "";   /* usize: the width is the target's */
        diag_error(loc, "integer literal -%" PRIu64 " out of range for %s%s",
                   (uint64_t)0 - value, type_name(type), range);
        return false;
    }
    int w = type_fixed_int_bits(type);
    if (w == 0) return true;   /* isize/usize: the width is the target's */
    uint64_t umax = w == 64 ? UINT64_MAX : ((uint64_t)1 << w) - 1;
    if (!type_is_signed(type)) {
        if (value > umax) {
            diag_error(loc, "integer literal %" PRIu64 " out of range for %s (0..%" PRIu64 ")",
                       value, type_name(type), umax);
            return false;
        }
        return true;
    }
    /* A literal written without a minus must be at most max; one written with
     * it (its two's-complement pattern in `value`) at least min. */
    int64_t max = (int64_t)(umax >> 1), min = -max - 1;
    bool fits = negative ? (int64_t)value <= 0 && (int64_t)value >= min
                         : value <= (uint64_t)max;
    if (!fits) {
        if (negative)
            diag_error(loc, "integer literal -%" PRIu64 " out of range for %s (%" PRId64
                       "..%" PRId64 ")", (uint64_t)0 - value, type_name(type), min, max);
        else
            diag_error(loc, "integer literal %" PRIu64 " out of range for %s (%" PRId64
                       "..%" PRId64 ")", value, type_name(type), min, max);
        return false;
    }
    return true;
}

/* Check a float literal for overflow/underflow detected by the parser.
 * Overflow means +/-inf in the target type; underflow means 0 from a nonzero
 * source.
 * Subnormals are accepted (C accepts them silently, so do we). Returns false
 * after reporting. */
static bool check_float_literal_range(Type *type, bool out_of_range, bool underflow, SrcLoc loc) {
    if (out_of_range) {
        if (type->kind == TYPE_FLOAT32)
            diag_error(loc, "float literal out of range for f32 (max ~3.4e38)");
        else
            diag_error(loc, "float literal out of range for f64 (max ~1.8e308)");
        return false;
    }
    if (underflow) {
        if (type->kind == TYPE_FLOAT32)
            diag_error(loc, "float literal underflows to zero in f32");
        else
            diag_error(loc, "float literal underflows to zero in f64");
        return false;
    }
    return true;
}

/* The integer quotient an integer-to-float widening would carry, or NULL.
 * `/` is the one operator whose integer and float readings differ for the
 * same operands, so an integer quotient that meets a float must say which
 * it means with a cast. The search looks through the arithmetic operators,
 * unary minus, checked/guarded markers and widenings the checker inserted;
 * anything else (a call, an index, a spelled cast, a name) ends it, so a
 * quotient bound with `let` first widens like any other integer. `is_int`
 * judges a node's type, so a generic instance can substitute first. */
static const Expr *widened_int_quotient(const Expr *e, bool (*is_int)(Type *, void *),
                                        void *ud) {
    while (e) {
        switch (e->kind) {
        case EXPR_GUARD:
            e = e->guard.body;
            continue;
        case EXPR_CAST:
            if (!e->cast.implicit) return NULL;
            e = e->cast.operand;
            continue;
        case EXPR_UNARY_PREFIX:
            if (e->unary_prefix.op != TOK_MINUS) return NULL;
            e = e->unary_prefix.operand;
            continue;
        case EXPR_BINARY: {
            TokenKind op = e->binary.op;
            if (op == TOK_SLASH && e->type && is_int(e->type, ud)) return e;
            if (op != TOK_PLUS && op != TOK_MINUS && op != TOK_STAR &&
                op != TOK_SLASH && op != TOK_PERCENT)
                return NULL;
            const Expr *q = widened_int_quotient(e->binary.left, is_int, ud);
            if (q) return q;
            e = e->binary.right;
            continue;
        }
        default:
            return NULL;
        }
    }
    return NULL;
}

/* The diagnostic for widened_int_quotient's find; `quotient` is its type. */
#define WIDENED_QUOTIENT_MSG \
    "%s division does not widen to %s implicitly; write (%s) a / b to divide " \
    "as %s, or (%s) (a / b) to keep the truncated quotient"

static bool concrete_is_int(Type *t, void *ud) {
    (void)ud;
    return type_is_integer(t);
}

static const Expr *static_fn_of(CheckCtx *ctx, Expr *e);
static Symbol *builtin_fn_sym(CheckCtx *ctx, BuiltinFn which);

/* Report that function value `e` has no C function pointer: only a static
 * function (static_fn_of) does, since C can hold only code it can name. */
static void report_no_c_pointer(SrcLoc loc, Expr *e) {
    if (e->kind == EXPR_FUNC) {
        diag_error(loc, "a capturing closure has no C function pointer: C has "
                   "nowhere to keep what it captures");
        return;
    }
    char *what = e->kind == EXPR_IDENT ? str_sprintf("'%s'", e->ident.name)
                                       : str_dup("this function value");
    diag_error(loc, "%s has no C function pointer: that takes a function known at "
               "compile time (a declared function, an extern, a non-capturing "
               "lambda, or a `let` bound to one)", what);
    free(what);
}

static Expr *widen_c_func_option(CheckCtx *ctx, Expr *e, Type *target);

/* Wrap an expression in an implicit widening cast.
 *
 * Provenance must carry through: a widen either produces a fresh scalar
 * (numeric widening, no provenance to speak of) or a pointer/slice that aliases
 * the same storage as its operand (const-add, slice const-change). In every
 * case the operand's provenance is the wrapper's provenance, so we copy it.
 * Without the copy, a stack value's PROV_STACK would become the arena-zeroed
 * default (PROV_UNKNOWN) and every escape sink reading the widened value
 * (return, global store, heap-field store, option payload, struct-literal
 * field) would miss it; e.g. assigning a stack `c"%.Ns{s}"` to a `const cstr`
 * global widens cstr to const cstr.
 *
 * Every implicit widening in concrete code passes through here, which makes
 * it the place an integer quotient widening to a float is refused. */
static Expr *wrap_widen(CheckCtx *ctx, Expr *e, Type *target) {
    if (e->type && e->type->kind == TYPE_OPTION && target->kind == TYPE_OPTION &&
        type_c_func_of(e->type->option.inner, target->option.inner))
        return widen_c_func_option(ctx, e, target);
    if (e->type && type_c_func_of(e->type, target) && !static_fn_of(ctx, e))
        report_no_c_pointer(e->loc, e);
    if (e->type && type_is_integer(e->type) && type_is_float(target)) {
        const Expr *q = widened_int_quotient(e, concrete_is_int, NULL);
        if (q) {
            const char *to = type_name(target);
            diag_error(q->loc, WIDENED_QUOTIENT_MSG, type_name(q->type), to, to, to, to);
        }
    }
    Expr *cast = arena_alloc(ctx->arena, sizeof(Expr));
    cast->kind = EXPR_CAST;
    cast->loc = e->loc;
    cast->type = target;
    cast->cast.target = target;
    cast->cast.operand = e;
    cast->cast.implicit = true;
    inherit_prov(cast, e);
    return cast;
}

/* An option of a function as one of its C function pointer: `some(f)` with
 * its function converted, or `none`. Any other option is known only at run
 * time. */
static Expr *widen_c_func_option(CheckCtx *ctx, Expr *e, Type *target) {
    if (e->kind == EXPR_SOME) {
        e->some_expr.value = wrap_widen(ctx, e->some_expr.value, target->option.inner);
    } else if (e->kind == EXPR_DEFAULT) {
        e->default_expr.target = target;
    } else {
        diag_error(e->loc, "an optional C function pointer takes some(f), with f a "
                   "function known at compile time, or none");
    }
    e->type = target;
    e->prov = PROV_STATIC;
    return e;
}

/* What an atomic or volatile builtin accepts behind its pointer. */
typedef enum {
    CELL_VOLATILE,  /* volatile_load/_store: an integer, bool or bit-layout struct,
                     * the types a device register holds */
    CELL_ATOMIC,    /* the atomic loads, stores, exchanges and compare-exchanges: an
                     * integer, bool, enum or bit-layout struct, or a pointer (T*,
                     * any*, or a pointer option, null for none), each one
                     * lock-free word whose equality compares its bits */
    CELL_ARITH,     /* atomic_fetch_add/_sub: an integer */
} CellKind;

/* Validate the pointer operand of an atomic or volatile builtin against
 * `kind`. Emits a diagnostic and returns false on violation. */
static bool atomic_pointee_ok(Type *pt, SrcLoc loc, const char *op_name, CellKind kind) {
    if (pt->kind != TYPE_POINTER) {
        diag_error(loc, "%s requires a pointer operand, got %s", op_name, type_name(pt));
        return false;
    }
    Type *cell = pt->pointer.pointee;
    if (cell->kind == TYPE_TYPE_VAR) {
        diag_error(loc, "%s requires a pointer to a concrete type; "
            "type variable %s is not supported", op_name, type_name(cell));
        return false;
    }
    bool ok = type_is_integer(cell);
    if (kind != CELL_ARITH)
        ok = ok || cell->kind == TYPE_BOOL || type_is_bits_struct(cell);
    if (kind == CELL_ATOMIC)
        ok = ok || cell->kind == TYPE_ENUM || cell->kind == TYPE_POINTER ||
             cell->kind == TYPE_ANY_PTR || cell->kind == TYPE_C_FUNC ||
             (cell->kind == TYPE_OPTION && option_inner_is_null_sentinel(cell->option.inner));
    if (!ok) {
        diag_error(loc, "%s requires a pointer to %s, got %s", op_name,
            kind == CELL_ARITH ? "an integer type"
            : kind == CELL_VOLATILE ? "an integer, bool or bit-layout struct type"
            : "an integer, bool, enum, bit-layout struct or pointer type",
            type_name(pt));
        return false;
    }
    return true;
}

/* Fit an atomic builtin's operand *slot (of type vt) to the cell type: equal,
 * or widened under the lossless rules. */
static void atomic_operand_fit(CheckCtx *ctx, Expr **slot, Type *vt, Type *cell,
                               const char *op, const char *what, SrcLoc loc) {
    if (type_eq(cell, vt)) return;
    if (type_can_widen(vt, cell)) *slot = wrap_widen(ctx, *slot, cell);
    else diag_error(loc, "%s %s type mismatch: %s vs %s", op, what, type_name(cell), type_name(vt));
}

/* A use of a captured `let mut` as the variable it is, not the `*ref` it became. */
static const Expr *captured_variable(const Expr *e) {
    return e->kind == EXPR_UNARY_PREFIX && e->unary_prefix.op == TOK_STAR &&
           e->unary_prefix.operand->kind == EXPR_IDENT &&
           e->unary_prefix.operand->ident.is_by_ref_capture ? e->unary_prefix.operand : e;
}

/* A value being stored, for the judgment of where it may go. */
typedef struct {
    Expr *from;         /* the value; of a call, the argument it comes from, or the variable
                         * a closure captured, as a use of it */
    enum {
        BY_ASSIGNMENT,
        BY_CALLEE,      /* the function called stores its argument */
        BY_CLOSURE,     /* a closure stores what it captured */
        BY_ARGUMENT,    /* the function that is the argument `from` stores what it is given */
    } by;
    ProvPair v;
    bool whole, lent;   /* as in FlowStore */
} Stored;

static bool check_store(CheckCtx *ctx, SrcLoc loc, const char *op, const Stored *s, Type *t,
                        Provenance dest, const char *place);
static void note_store(CheckCtx *ctx, SrcLoc loc, Provenance dest, const Stored *s);
static bool is_lent_address(const Expr *e);
static const Expr *written_address(const Expr *e);
static bool in_captured_copy(const Expr *lv);
static void note_frame_link(CheckCtx *ctx);
static void taint_variable(CheckCtx *ctx, Variable v, ProvPair p, bool whole);
static void taint_contents(CheckCtx *ctx, Variable v, Provenance p);

/* A store of a value tagged `v` into lvalue `lv` changes what the binding it
 * lies in holds. A whole binding takes the value's tags. A field, tuple
 * element or inline-array element lies in the binding's own bytes, and a
 * struct has one tag for all it holds, so only a stack or parameter tag is merged into
 * it: any other would weaken the tag of the fields not written. An element of a
 * slice or pointer is among the binding's contents. Memory reached through a
 * pointer's field or `*p` is no binding's, but a local pointer to it notes what
 * the function was given that is stored there. */
static void taint_stored_binding(CheckCtx *ctx, Expr *lv, ProvPair v) {
    bool contents = false, whole = lv->kind == EXPR_IDENT;
    Expr *root = lv;
    while (root->kind != EXPR_IDENT) {
        if (root->kind == EXPR_GUARD)
            root = root->guard.body;
        else if (root->kind == EXPR_FIELD && !root->field.resolved_member)
            root = root->field.object;
        else if (root->kind == EXPR_INDEX) {
            root = root->index.object;
            bool inside = (root->type && root->type->kind == TYPE_STRUCT) ||
                ((root->kind == EXPR_FIELD || root->kind == EXPR_DEREF_FIELD) &&
                 root->field.fixed_array_type);
            if (!inside) contents = true;
        } else if (captured_variable(root) != root) {
            whole = root == lv;
            root = root->unary_prefix.operand;
        } else {
            /* Memory from alloc that a local points at may go on to the caller. */
            const Expr *p = root->kind == EXPR_DEREF_FIELD ? root->field.object
                          : root->kind == EXPR_UNARY_PREFIX ? root->unary_prefix.operand : NULL;
            if (p) p = captured_variable(p);
            if (p && p->kind == EXPR_IDENT && p->ident.is_local && prov_is_given(v.prov))
                taint_contents(ctx, find_variable(ctx->scope, p->ident.codegen_name), v.prov);
            return;
        }
    }
    if (!root->ident.is_local) return;
    Variable var = find_variable(ctx->scope, root->ident.codegen_name);
    if (contents) taint_contents(ctx, var, v.prov);
    else taint_variable(ctx, var, v, whole);
}

/* An atomic write of v into the cell p points at escapes as `*p = v` does, and a local
 * cell, `&lv`, holds it from then on. */
static void atomic_store_escape(CheckCtx *ctx, Expr *p, Expr *v, const char *op, SrcLoc loc) {
    if (!type_has_provenance(v->type)) return;
    Expr *cell = p->kind == EXPR_UNARY_PREFIX && p->unary_prefix.op == TOK_AMP
               ? p->unary_prefix.operand : NULL;
    Stored s = { .from = v, .v = prov_of(v), .lent = is_lent_address(v),
                 .whole = cell && captured_variable(cell) != cell };
    if (!check_store(ctx, loc, op, &s, v->type, p->prov, "memory")) return;
    note_store(ctx, loc, p->prov, &s);
    if (cell) taint_stored_binding(ctx, cell, s.v);
}

static Type *check_atomic_rmw(CheckCtx *ctx, Expr *e) {
    static const char *names[] = { "atomic_fetch_add", "atomic_fetch_sub",
                                   "atomic_exchange", "atomic_compare_exchange" };
    AtomicRmwOp rop = e->atomic_rmw.op;
    const char *op = names[rop];
    Type *pt = check_operand(ctx, e->atomic_rmw.ptr);
    Type *vt = check_operand(ctx, e->atomic_rmw.value);
    Type *dt = e->atomic_rmw.desired ? check_operand(ctx, e->atomic_rmw.desired) : NULL;
    if (type_is_error(pt) || type_is_error(vt) || (dt && type_is_error(dt))) return poison(e);
    bool arith = rop == RMW_FETCH_ADD || rop == RMW_FETCH_SUB;
    if (!atomic_pointee_ok(pt, e->loc, op, arith ? CELL_ARITH : CELL_ATOMIC)) return poison(e);
    if (pt->is_const) {
        diag_error(e->loc, "cannot %s through const pointer", op);
        return poison(e);
    }
    Type *cell = pt->pointer.pointee;
    atomic_operand_fit(ctx, &e->atomic_rmw.value, vt, cell, op,
                       rop == RMW_CAS ? "expected value" : "value", e->loc);
    if (dt) atomic_operand_fit(ctx, &e->atomic_rmw.desired, dt, cell, op, "desired value", e->loc);
    atomic_store_escape(ctx, e->atomic_rmw.ptr, dt ? e->atomic_rmw.desired : e->atomic_rmw.value,
                        op, e->loc);
    e->type = cell;
    return e->type;
}

static Type *check_match(CheckCtx *ctx, Expr *e);
static Type *check_asm(CheckCtx *ctx, Expr *e);
static bool may_fold_const(Expr *e);
/* A scalar integer value read from a literal, normalized to 64 bits. */
typedef struct { uint64_t val; int width; bool is_signed; } ConstScalar;
static bool const_read_scalar(Expr *e, ConstScalar *out);
static Expr *const_make_int(CheckCtx *ctx, Type *t, uint64_t v, SrcLoc loc);

/* ---- Generic unification ---- */

/* The type of a fresh one-level copy of `t` (alloc or alloca of a slice or
 * string): the storage is new, so its slots are writable. */
static Type *fresh_copy_type(Arena *arena, Type *t) {
    return type_strip_const(arena, t);
}

/* A fixed-array field is assigned by copying the source slice's elements, so
 * the source itself may be read-only. What must fit is the element type, which
 * must convert to the field's without changing representation, since the copy
 * is a memcpy. */
static bool fixed_array_copy_ok(Type *src, Type *fixed) {
    return src->kind == TYPE_SLICE &&
           type_widen_repr_preserving(src->slice.elem, fixed->fixed_array.elem);
}

/* Report why `src` cannot fill fixed-array field `field` of type `fixed`. */
static void report_fixed_array_copy(Arena *arena, SrcLoc loc, const char *field,
                                    Type *src, Type *fixed) {
    Type *want = fixed->fixed_array.elem;
    diag_error(loc, "field '%s': expected %s, got %s", field,
        arena_sprintf(arena, "%s", type_name(type_slice(arena, want))),
        arena_sprintf(arena, "%s", type_name(src)));
}

/* The argument's element (or pointee) as a parameter's element is matched
 * against it. Behind a read-only reference the element may gain `const`, as in
 * the widening of concrete types (elem_gains_const), so a `const (const 'a*)[]`
 * takes an `i32*[]` and binds 'a = i32. */
static Type *elem_arg(Arena *arena, bool readonly, Type *param_elem, Type *arg_elem) {
    if (readonly && param_elem && arg_elem && param_elem->is_const &&
        param_elem->kind == arg_elem->kind)
        return type_make_const(arena, arg_elem);
    return arg_elem;
}

/* Unify a (possibly generic) parameter type against a concrete argument type.
 * Binds type variables in var_names/bindings. Returns true on success. */
static bool unify(Arena *arena, Type *param_type, Type *arg_type,
                  const char **var_names, Type **bindings, int var_count) {
    diag_stack_check_here();
    if (!param_type || !arg_type) return param_type == arg_type;
    if (arg_type->kind == TYPE_ERROR) return true;

    if (param_type->kind == TYPE_TYPE_VAR) {
        /* Find this variable */
        for (int i = 0; i < var_count; i++) {
            if (var_names[i] == param_type->type_var.name) {
                if (bindings[i]) {
                    /* Already bound: check consistency */
                    return type_eq(bindings[i], arg_type);
                }
                bindings[i] = arg_type;
                return true;
            }
        }
        return false; /* unknown type var */
    }

    if (param_type->kind != arg_type->kind) {
        /* Handle kind mismatches between TYPE_STUB, TYPE_STRUCT, and TYPE_UNION.
         * Stubs are kind-agnostic type references; unify their type_args so
         * generic type variables get bound correctly. */
        bool p_is_udt = param_type->kind == TYPE_STRUCT || param_type->kind == TYPE_UNION || param_type->kind == TYPE_STUB;
        bool a_is_udt = arg_type->kind == TYPE_STRUCT || arg_type->kind == TYPE_UNION || arg_type->kind == TYPE_STUB;
        if (p_is_udt && a_is_udt) {
            int pa = (param_type->kind == TYPE_STRUCT) ? param_type->struc.type_arg_count
                   : (param_type->kind == TYPE_UNION) ? param_type->unio.type_arg_count
                   : param_type->stub.type_arg_count;
            int aa = (arg_type->kind == TYPE_STRUCT) ? arg_type->struc.type_arg_count
                   : (arg_type->kind == TYPE_UNION) ? arg_type->unio.type_arg_count
                   : arg_type->stub.type_arg_count;
            Type **pt_args = (param_type->kind == TYPE_STRUCT) ? param_type->struc.type_args
                           : (param_type->kind == TYPE_UNION) ? param_type->unio.type_args
                           : param_type->stub.type_args;
            Type **at_args = (arg_type->kind == TYPE_STRUCT) ? arg_type->struc.type_args
                           : (arg_type->kind == TYPE_UNION) ? arg_type->unio.type_args
                           : arg_type->stub.type_args;
            if (pa > 0 && pa == aa) {
                for (int i = 0; i < pa; i++)
                    if (!unify(arena, pt_args[i], at_args[i], var_names, bindings, var_count))
                        return false;
                return true;
            }
            const char *na = (param_type->kind == TYPE_STRUCT) ? param_type->struc.name
                           : (param_type->kind == TYPE_UNION) ? param_type->unio.name
                           : param_type->stub.name;
            const char *nb = (arg_type->kind == TYPE_STRUCT) ? arg_type->struc.name
                           : (arg_type->kind == TYPE_UNION) ? arg_type->unio.name
                           : arg_type->stub.name;
            return na == nb;
        }
        /* A fixed-array field is filled by copying a slice's elements, so it
         * binds to the element (see fixed_array_copy_ok). */
        if (param_type->kind == TYPE_FIXED_ARRAY && arg_type->kind == TYPE_SLICE)
            return unify(arena, param_type->fixed_array.elem,
                         arg_type->slice.elem,
                         var_names, bindings, var_count);
        return false;
    }

    switch (param_type->kind) {
    case TYPE_POINTER:
        if (param_type->is_const != arg_type->is_const) {
            if (param_type->is_const && !arg_type->is_const) { /* non-const to const ok */ }
            else return false;
        }
        return unify(arena, param_type->pointer.pointee,
                     elem_arg(arena, param_type->is_const, param_type->pointer.pointee,
                              arg_type->pointer.pointee),
                     var_names, bindings, var_count);
    case TYPE_SLICE:
        if (param_type->is_const != arg_type->is_const) {
            if (param_type->is_const && !arg_type->is_const) { /* non-const to const ok */ }
            else return false;
        }
        return unify(arena, param_type->slice.elem,
                     elem_arg(arena, param_type->is_const, param_type->slice.elem,
                              arg_type->slice.elem),
                     var_names, bindings, var_count);
    case TYPE_OPTION:
        return unify(arena, param_type->option.inner, arg_type->option.inner,
                     var_names, bindings, var_count);
    case TYPE_RESULT:
        return unify(arena, param_type->result.inner, arg_type->result.inner,
                     var_names, bindings, var_count);
    case TYPE_FIXED_ARRAY: {
        /* Size unification. A symbolic param size binds against the argument's
         * concrete count (as a TYPE_CONST_INT) or unifies with its symbolic
         * size; an expression-form param size is checked by evaluation once
         * its vars are bound (args unify left-to-right, so a plain wide<'n>
         * param earlier in the list has already pinned 'n). */
        Type *pref = param_type->fixed_array.size_ref;
        Type *aref = arg_type->fixed_array.size_ref;
        if (pref) {
            Type *asize = aref ? aref : type_const_int(arena, arg_type->fixed_array.size);
            if (pref->kind == TYPE_TYPE_VAR) {
                if (!unify(arena, pref, asize, var_names, bindings, var_count))
                    return false;
            } else {
                /* TYPE_CONST_EXPR: evaluate under current bindings and compare */
                int64_t pv;
                if (!const_type_eval(pref, var_names, bindings, var_count, &pv)) {
                    SrcLoc d; (void)const_eval_take_error(&d);
                    return false;   /* unresolvable here: conservative fail */
                }
                if (asize->kind != TYPE_CONST_INT || asize->const_int.value != pv)
                    return false;
            }
        } else if (aref || param_type->fixed_array.size != arg_type->fixed_array.size) {
            return false;
        }
        return unify(arena, param_type->fixed_array.elem, arg_type->fixed_array.elem,
                     var_names, bindings, var_count);
    }
    case TYPE_FUNC: case TYPE_C_FUNC:
        if (param_type->func.param_count != arg_type->func.param_count) return false;
        for (int i = 0; i < param_type->func.param_count; i++)
            if (!unify(arena, param_type->func.param_types[i], arg_type->func.param_types[i],
                       var_names, bindings, var_count))
                return false;
        return unify(arena, param_type->func.return_type, arg_type->func.return_type,
                     var_names, bindings, var_count);
    case TYPE_STRUCT:
        /* If both have type_args, unify them (covers same-name and different-name cases) */
        if (param_type->struc.type_arg_count > 0 &&
            arg_type->struc.type_arg_count == param_type->struc.type_arg_count) {
            for (int i = 0; i < param_type->struc.type_arg_count; i++) {
                if (!unify(arena, param_type->struc.type_args[i], arg_type->struc.type_args[i],
                           var_names, bindings, var_count))
                    return false;
            }
            return true;
        }
        /* A tuple's name comes from its element types, and it has no type
         * arguments: {'k, i32} against {'k, i32}, the first a parameter's and the
         * second written with the enclosing function's own 'k, still binds. */
        if (param_type->struc.name == arg_type->struc.name &&
            !(param_type->struc.is_tuple && type_contains_type_var(param_type)))
            return true;
        /* If param has type-var fields, try unifying field-by-field */
        if (param_type->struc.field_count > 0 &&
            param_type->struc.field_count == arg_type->struc.field_count) {
            for (int i = 0; i < param_type->struc.field_count; i++) {
                if (!unify(arena, param_type->struc.fields[i].type, arg_type->struc.fields[i].type,
                           var_names, bindings, var_count))
                    return false;
            }
            return true;
        }
        return false;
    case TYPE_UNION:
        /* If both have type_args, unify them */
        if (param_type->unio.type_arg_count > 0 &&
            arg_type->unio.type_arg_count == param_type->unio.type_arg_count) {
            for (int i = 0; i < param_type->unio.type_arg_count; i++) {
                if (!unify(arena, param_type->unio.type_args[i], arg_type->unio.type_args[i],
                           var_names, bindings, var_count))
                    return false;
            }
            return true;
        }
        if (param_type->unio.name == arg_type->unio.name)
            return true;
        /* If param has type-var variants, try unifying variant-by-variant */
        if (param_type->unio.variant_count > 0 &&
            param_type->unio.variant_count == arg_type->unio.variant_count) {
            for (int i = 0; i < param_type->unio.variant_count; i++) {
                if (!unify(arena, param_type->unio.variants[i].payload, arg_type->unio.variants[i].payload,
                           var_names, bindings, var_count))
                    return false;
            }
            return true;
        }
        return false;
    case TYPE_STUB:
        /* Unify type_args if both stubs have them */
        if (param_type->stub.type_arg_count > 0 &&
            arg_type->stub.type_arg_count == param_type->stub.type_arg_count) {
            for (int i = 0; i < param_type->stub.type_arg_count; i++) {
                if (!unify(arena, param_type->stub.type_args[i], arg_type->stub.type_args[i],
                           var_names, bindings, var_count))
                    return false;
            }
            return true;
        }
        return param_type->stub.name == arg_type->stub.name;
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
    return type_eq(param_type, arg_type);
}


/* The declaration a checked name refers to: a bare name's resolved_sym or a
 * module-qualified name's resolved_member. NULL for anything else, including
 * a local binding. */
static Symbol *expr_symbol(Expr *e) {
    if (e->kind == EXPR_IDENT) return e->ident.resolved_sym;
    if (e->kind == EXPR_FIELD || e->kind == EXPR_DEREF_FIELD) return e->field.resolved_member;
    return NULL;
}

/* The module a checked name denotes: a module, or the companion module of a
 * type that shares its name. NULL when it denotes no module. */
static Symbol *expr_module(Expr *e) {
    Symbol *s = expr_symbol(e);
    if (s && s->kind == DECL_MODULE) return s;
    if (e->kind == EXPR_IDENT) return e->ident.companion_module;
    if (e->kind == EXPR_FIELD) return e->field.companion_module;
    return NULL;
}

/* The callee symbol of an EXPR_CALL whose callee has been checked: a bare
 * name's resolved_sym, or a qualified name's member of the module its object
 * denotes. */
static Symbol *find_callee_symbol(CheckCtx *ctx, Expr *callee) {
    (void)ctx;
    if (callee->kind == EXPR_IDENT)
        return callee->ident.resolved_sym;
    if (callee->kind == EXPR_FIELD) {
        Symbol *mod = expr_module(callee->field.object);
        if (mod && mod->members)
            return symtab_lookup(mod->members, callee->field.name);
    }
    return NULL;
}

/* Recursively walk a return type and register/mangle any generic structs/unions.
 * Returns the (possibly modified) type with mangled names. */
static Type *resolve_generic_types_in_ret(CheckCtx *ctx, Type *t) {
    if (!t) return t;
    switch (t->kind) {
    case TYPE_POINTER: {
        Type *inner = resolve_generic_types_in_ret(ctx, t->pointer.pointee);
        if (inner != t->pointer.pointee) {
            Type *r = type_pointer(ctx->arena, inner);
            if (t->is_const) r = type_make_const(ctx->arena, r);
            return r;
        }
        return t;
    }
    case TYPE_OPTION: {
        Type *inner = resolve_generic_types_in_ret(ctx, t->option.inner);
        if (inner != t->option.inner) return type_option(ctx->arena, inner);
        return t;
    }
    case TYPE_RESULT: {
        Type *inner = resolve_generic_types_in_ret(ctx, t->result.inner);
        if (inner != t->result.inner) return type_result(ctx->arena, inner);
        return t;
    }
    case TYPE_SLICE: {
        Type *inner = resolve_generic_types_in_ret(ctx, t->slice.elem);
        if (inner != t->slice.elem) {
            Type *r = type_slice(ctx->arena, inner);
            if (t->is_const) r = type_make_const(ctx->arena, r);
            return r;
        }
        return t;
    }
    case TYPE_FUNC: case TYPE_C_FUNC: {
        /* A returned function value names instances in its signature. */
        int n = t->func.param_count;
        bool changed = false;
        Type **params = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)(n > 0 ? n : 1));
        for (int i = 0; i < n; i++) {
            params[i] = resolve_generic_types_in_ret(ctx, t->func.param_types[i]);
            if (params[i] != t->func.param_types[i]) changed = true;
        }
        Type *ret = resolve_generic_types_in_ret(ctx, t->func.return_type);
        if (ret != t->func.return_type) changed = true;
        if (!changed) return t;
        Type *r = arena_alloc(ctx->arena, sizeof(Type));
        *r = *t;
        r->func.param_types = params;
        r->func.return_type = ret;
        return r;
    }
    case TYPE_STRUCT:
    case TYPE_UNION: {
        /* A tuple in the return type carries its instantiation in fields, not in a
         * symtab template, so re-canonicalize and register it directly. */
        if (t->kind == TYPE_STRUCT && t->struc.is_tuple)
            return resolve_tuple(ctx, t, resolve_generic_types_in_ret);
        const char *type_base_name = (t->kind == TYPE_STRUCT) ? t->struc.name : t->unio.name;
        /* Look up the original type symbol */
        Symbol *type_sym = symtab_lookup_kind(ctx->symtab, type_base_name,
            t->kind == TYPE_STRUCT ? DECL_STRUCT : DECL_UNION);
        if (!type_sym) {
            /* Search module member symtabs */
            for (SymbolTable *g = ctx->symtab; g && !type_sym; g = g->outer) {
                for (int si = 0; si < g->count && !type_sym; si++) {
                    Symbol *s = &g->symbols[si];
                    if (s->kind != DECL_MODULE || !s->members) continue;
                    for (int mi2 = 0; mi2 < s->members->count; mi2++) {
                        Symbol *ms = &s->members->symbols[mi2];
                        if (!ms->type) continue;
                        if ((ms->type->kind == TYPE_STRUCT && ms->type->struc.name == type_base_name) ||
                            (ms->type->kind == TYPE_UNION && ms->type->unio.name == type_base_name)) {
                            type_sym = ms; break;
                        }
                    }
                }
            }
        }
        if (!type_sym || !type_sym->is_generic) return t;

        int tntp = type_sym->type_param_count;
        Type **type_bindings = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)tntp);
        memset(type_bindings, 0, sizeof(Type*) * (size_t)tntp);

        /* Use type_args if available (preferred), otherwise unify fields/variants */
        if (t->kind == TYPE_STRUCT && t->struc.type_arg_count == tntp) {
            for (int i = 0; i < tntp; i++)
                type_bindings[i] = t->struc.type_args[i];
        } else if (t->kind == TYPE_UNION && t->unio.type_arg_count == tntp) {
            for (int i = 0; i < tntp; i++)
                type_bindings[i] = t->unio.type_args[i];
        } else {
            Type *tmpl_type = type_sym->type;
            if (t->kind == TYPE_STRUCT && tmpl_type->kind == TYPE_STRUCT) {
                for (int fi = 0; fi < tmpl_type->struc.field_count &&
                                 fi < t->struc.field_count; fi++) {
                    unify(ctx->arena, tmpl_type->struc.fields[fi].type, t->struc.fields[fi].type,
                          type_sym->type_params, type_bindings, tntp);
                }
            } else if (t->kind == TYPE_UNION && tmpl_type->kind == TYPE_UNION) {
                for (int vi = 0; vi < tmpl_type->unio.variant_count &&
                                 vi < t->unio.variant_count; vi++) {
                    if (tmpl_type->unio.variants[vi].payload && t->unio.variants[vi].payload) {
                        unify(ctx->arena, tmpl_type->unio.variants[vi].payload, t->unio.variants[vi].payload,
                              type_sym->type_params, type_bindings, tntp);
                    }
                }
            }
        }

        /* Check all bindings resolved */
        for (int i = 0; i < tntp; i++) {
            if (!type_bindings[i]) return t;
        }

        /* A binding may itself name a generic instance: `box<box<i32>>` arises
         * whenever a generic function's result feeds another's argument. Resolve
         * each one so the inner instance is registered (otherwise its C struct is
         * never defined). Recursion strips one type constructor per level, and
         * struct fields are not descended, so it terminates. */
        for (int i = 0; i < tntp; i++)
            type_bindings[i] = resolve_generic_types_in_ret(ctx, type_bindings[i]);

        Type *inst = type_substitute(ctx->arena, type_sym->type,
            type_sym->type_params, type_bindings, tntp);
        if (inst == type_sym->type) inst = type_copy(ctx->arena, inst);
        const char *type_mangled = register_aggregate_instance(ctx, type_sym, type_base_name,
            type_sym->ns_prefix, type_bindings, tntp, inst);

        Type *result = type_copy(ctx->arena, t);
        if (result->kind == TYPE_STRUCT) {
            result->struc.name = type_mangled;
            result->struc.type_args = type_bindings;
            result->struc.type_arg_count = tntp;
        } else {
            result->unio.name = type_mangled;
            result->unio.type_args = type_bindings;
            result->unio.type_arg_count = tntp;
        }
        return result;
    }
    CASE_TYPE_PRIMITIVES:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_FIXED_ARRAY:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_STUB:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
    return t;
}

static void check_tuple_destruct(CheckCtx *ctx, Pattern *pat, Type *tup, bool is_mut, SrcLoc loc);

/* Bind the names a pattern introduces as poison, after the value it
 * destructures (or matches) failed to check, so their uses do not cascade into
 * "undefined name" errors. A name already bound in the pattern's scope is not
 * bound again: with no type to judge by, a repeated name may be a no-payload
 * variant, not a duplicate binding. */
static void bind_pattern_poison(Pattern *p, void *vctx) {
    CheckCtx *ctx = vctx;
    if (p->kind == PAT_BINDING) {
        bool bound = false;
        for (int i = 0; i < ctx->scope->local_count; i++)
            if (ctx->scope->locals[i].name == p->binding.name) bound = true;
        if (!p->binding.codegen_name)
            p->binding.codegen_name = local_c_name(ctx->arena, p->binding.name);
        if (!bound)
            scope_add(ctx->scope, p->binding.name, p->binding.codegen_name, type_error(),
                      false, p->loc);
    }
    pattern_for_each_child(p, bind_pattern_poison, vctx);
}

/* After checking pattern `p`: when the check reported an error (more than
 * `errs_before`), it may have stopped before binding every name, so bind
 * the rest as poison. Their uses are then not each reported as undefined. */
static void bind_unbound_after_error(CheckCtx *ctx, Pattern *p, int errs_before) {
    if (diag_error_count() > errs_before) bind_pattern_poison(p, ctx);
}

/* Add a binding introduced by a pattern or for-loop header. Its type is the
 * piece's own, and it inherits both provenance tags of the value
 * it is taken out of (ctx->bind_prov, set by the caller), since a field,
 * payload or element read passes both through. Only provenance-carrying types
 * take the tags: a plain i32 destructured out of a stack tuple holds nothing
 * that can dangle, and tagging it would only add noise to the sinks that don't
 * gate on the type themselves. */
static void add_pattern_binding(CheckCtx *ctx, const char *name, const char *codegen_name,
                                Type *t, bool is_mut, SrcLoc loc) {
    LocalBinding *b = scope_add(ctx->scope, name, codegen_name, t, is_mut, loc);
    if (type_has_provenance(t)) {
        b->prov = ctx->bind_prov.prov;
        b->elem_prov = ctx->bind_prov.elem_prov;
    }
}

/* Recursively check a struct destructuring pattern, adding bindings to scope */
static void check_destruct_pattern(CheckCtx *ctx, Pattern *pat, Type *struct_type, bool is_mut, SrcLoc loc) {
    if (type_is_error(struct_type)) return;
    if (pat->kind != PAT_STRUCT) {
        diag_error(pat->loc, "expected struct destructuring pattern");
        return;
    }
    if (struct_type->kind != TYPE_STRUCT) {
        diag_error(loc, "cannot destructure non-struct type %s", type_name(struct_type));
        return;
    }
    if (struct_type->struc.is_tuple) {
        diag_error(loc, "use positional destructuring '{ a, b }' for tuple type %s",
            type_name(struct_type));
        return;
    }
    if (struct_type->struc.is_c_union) {
        diag_error(loc, "cannot destructure extern union type '%s'", type_name(struct_type));
        return;
    }

    for (int i = 0; i < pat->struc.field_count; i++) {
        const char *fname = pat->struc.fields[i].name;
        Pattern *inner = pat->struc.fields[i].pattern;

        Type *field_type = struct_field_type(struct_type, fname);
        if (!field_type) {
            diag_error(loc, "struct '%s' has no field '%s'", type_name(struct_type), fname);
            continue;
        }

        field_type = resolve_type(ctx, field_type);
        pat->struc.fields[i].resolved_type = field_type;

        if (inner->kind == PAT_BINDING) {
            if (!inner->binding.codegen_name)
                inner->binding.codegen_name = local_c_name(ctx->arena, inner->binding.name);
            add_pattern_binding(ctx, inner->binding.name, inner->binding.codegen_name,
                                field_type, is_mut, inner->loc);
        } else if (inner->kind == PAT_WILDCARD) {
            /* skip this field */
        } else if (inner->kind == PAT_STRUCT) {
            check_destruct_pattern(ctx, inner, field_type, is_mut, loc);
        } else if (inner->kind == PAT_TUPLE) {
            check_tuple_destruct(ctx, inner, field_type, is_mut, loc);
        } else if (inner->kind == PAT_OR) {
            diag_error(inner->loc, "or-patterns are not allowed in let destructuring");
            return;
        } else {
            diag_error(inner->loc, "unsupported pattern in let destructuring");
            return;
        }
    }
}

/* Recursively check a positional tuple destructuring pattern, binding each
 * element in order. Like check_destruct_pattern, but matches by position
 * against the tuple's element types rather than by field name. */
static void check_tuple_destruct(CheckCtx *ctx, Pattern *pat, Type *tup, bool is_mut, SrcLoc loc) {
    if (type_is_error(tup)) return;
    if (pat->kind != PAT_TUPLE) {
        diag_error(pat->loc, "expected tuple destructuring pattern");
        return;
    }
    if (tup->kind != TYPE_STRUCT || !tup->struc.is_tuple) {
        diag_error(loc, "positional destructuring '{ a, b }' requires a tuple, got %s",
            type_name(tup));
        return;
    }
    if (pat->tuple_pat.pattern_count != tup->struc.field_count) {
        diag_error(loc, "tuple %s has %d elements but the pattern binds %d",
            type_name(tup), tup->struc.field_count, pat->tuple_pat.pattern_count);
        return;
    }
    pat->tuple_pat.resolved_types = arena_alloc(ctx->arena,
        sizeof(Type*) * (size_t)(pat->tuple_pat.pattern_count > 0 ? pat->tuple_pat.pattern_count : 1));

    for (int i = 0; i < pat->tuple_pat.pattern_count; i++) {
        Type *elem_type = resolve_type(ctx, tup->struc.fields[i].type);
        pat->tuple_pat.resolved_types[i] = elem_type;
        Pattern *inner = pat->tuple_pat.patterns[i];

        if (inner->kind == PAT_BINDING) {
            if (!inner->binding.codegen_name)
                inner->binding.codegen_name = local_c_name(ctx->arena, inner->binding.name);
            add_pattern_binding(ctx, inner->binding.name, inner->binding.codegen_name,
                                elem_type, is_mut, inner->loc);
        } else if (inner->kind == PAT_WILDCARD) {
            /* skip this element */
        } else if (inner->kind == PAT_STRUCT) {
            check_destruct_pattern(ctx, inner, elem_type, is_mut, loc);
        } else if (inner->kind == PAT_TUPLE) {
            check_tuple_destruct(ctx, inner, elem_type, is_mut, loc);
        } else if (inner->kind == PAT_OR) {
            diag_error(inner->loc, "or-patterns are not allowed in let destructuring");
            return;
        } else {
            diag_error(inner->loc, "unsupported pattern in let destructuring");
            return;
        }
    }
}

/* Bind every name in a for-loop element pattern with the error type, so the
 * loop body still type-checks (avoiding cascading "undefined name" errors)
 * when the element type couldn't be determined. */
static void for_pattern_bind_error(CheckCtx *ctx, Pattern *pat) {
    switch (pat->kind) {
    case PAT_BINDING:
        scope_add(ctx->scope, pat->binding.name, pat->binding.name, type_error(), false, pat->loc);
        break;
    case PAT_TUPLE:
        for (int i = 0; i < pat->tuple_pat.pattern_count; i++)
            for_pattern_bind_error(ctx, pat->tuple_pat.patterns[i]);
        break;
    case PAT_STRUCT:
        for (int i = 0; i < pat->struc.field_count; i++)
            for_pattern_bind_error(ctx, pat->struc.fields[i].pattern);
        break;
    default:
        break;
    }
}

/* Report any name a single binding construct introduces twice, looking at the
 * locals it just added to `s` (everything from index `first` on). `what` names
 * the construct for the diagnostic ("pattern", "for-loop header").
 *
 * Reading the scope rather than re-walking the pattern avoids a second walker,
 * and it runs after PAT_BINDING to PAT_VARIANT conversion, so a no-payload
 * variant name repeated in two field positions is not a binding at all. It
 * also catches collisions no pattern walk would see, like a `for` element and
 * index var sharing a name. Two bindings of one name would emit two
 * declarations of the same C name in one scope; like the ML family and Rust,
 * FC rejects rather than picking a winner. */
static void check_dup_bindings(Scope *s, int first, const char *what) {
    for (int i = first; i < s->local_count; i++) {
        for (int j = first; j < i; j++) {
            if (!s->locals[i].name || !s->locals[j].name) continue;
            if (strcmp(s->locals[i].name, s->locals[j].name) != 0) continue;
            diag_error(s->locals[i].def_loc,
                "duplicate binding '%s' in this %s; a name may be bound only once",
                s->locals[i].name, what);
            break;
        }
    }
}

/* Bind a for-loop's element to the loop scope. With a destructure pattern,
 * generate the element temp name and check the pattern against elem_type
 * (reusing the let-destructuring checkers); otherwise bind the plain name.
 * For-loop element bindings are always immutable (a fresh copy per iteration). */
static void bind_for_element(CheckCtx *ctx, Expr *e, Type *elem_type) {
    if (e->for_expr.var_pattern) {
        e->for_expr.elem_tmp = arena_sprintf(ctx->arena, "_fe_%d", local_id_counter++);
        int errs = diag_error_count();
        if (e->for_expr.var_pattern->kind == PAT_TUPLE)
            check_tuple_destruct(ctx, e->for_expr.var_pattern, elem_type, false, e->loc);
        else
            check_destruct_pattern(ctx, e->for_expr.var_pattern, elem_type, false, e->loc);
        bind_unbound_after_error(ctx, e->for_expr.var_pattern, errs);
    } else {
        if (!e->for_expr.var_codegen_name)
            e->for_expr.var_codegen_name = local_c_name(ctx->arena, e->for_expr.var);
        add_pattern_binding(ctx, e->for_expr.var, e->for_expr.var_codegen_name,
                            elem_type, false, e->for_expr.var_loc);
    }
}

/* Returns the result type if type_name.prop is a valid static type property,
 * NULL if type_name is not a primitive type name (fall through to normal resolution).
 * Returns the (Type*)-1 sentinel if it is a type name but the property is
 * invalid. Sets *codegen_out to the C constant string to emit on success. */
static Type *resolve_type_property(const char *type_name, const char *prop,
                                   const char **codegen_out) {
    Type *t = type_from_name(type_name, (int)strlen(type_name));
    if (!t) return NULL;  /* not a type name at all: fall through */
    Type *pt = type_property_type(t, prop);
    if (!pt) return (Type *)-1;  /* e.g. bool.min, or i32.nan */
    *codegen_out = type_property_c(t, prop);
    return pt;
}

/* A non-function `let` outside any function (decl_is_static: at the top
 * level or in a module) is a constant: its initializer is a constant
 * expression, so it is a single program-lifetime object the compiler
 * statically initializes, emitted `const` into read-only memory. `let mut`
 * there is the writable global.
 *
 * Both spellings of a reference carry the Symbol: a bare name resolves onto
 * EXPR_IDENT.resolved_sym (set by every global path in name resolution), a
 * qualified `m.x` onto EXPR_FIELD.resolved_member. Reading them here derives
 * read-only-ness in one place rather than stamping it alongside is_mut on
 * each global resolution path. */
static bool sym_is_static_const(Symbol *s) {
    return s && s->decl && decl_is_static(s->decl) && !s->decl->let.is_mut &&
           s->decl->let.init && s->decl->let.init->kind != EXPR_FUNC;
}

/* The constant this expression names directly, or NULL. This is the one
 * place the two spellings are turned into a Symbol. */
static Symbol *ro_const_sym(Expr *e) {
    if (!e) return NULL;
    Symbol *s = expr_symbol(e);
    return sym_is_static_const(s) ? s : NULL;
}

/* The read-only binding whose own bytes this path lies in, or NULL. The path
 * goes only through value fields, tuple elements and inline-array elements,
 * which all lie inside the binding's bytes, and ends at the binding's name. A
 * dereference, a field through a pointer, or a slice element leaves the
 * binding for memory it only points at, whose writability is the reference's
 * type's business (spec: "What a `let` freezes"), so the path has no root.
 *
 * This is the `let` rule's one walker, the same at every scope (spec: "The
 * rule is the same for every binding"): the root is a local, parameter, loop
 * or pattern variable, or a session binding (an EXPR_IDENT that is not a
 * `let mut`), or a constant, named bare or qualified (ro_const_sym tells it
 * apart, for its diagnostic). A `let mut` at any scope is not a root, and
 * neither is a qualified module member that is not a constant: a `let mut`
 * global, or a function. */
static Expr *readonly_storage_root(Expr *t) {
    if (!t) return NULL;
    if (ro_const_sym(t)) return t;
    switch (t->kind) {
    case EXPR_IDENT:
        return (t->type && t->type->kind != TYPE_FUNC && !t->ident.is_std_stream &&
                !t->ident.is_mut) ? t : NULL;
    case EXPR_FIELD:
        if (t->field.resolved_member) return NULL;
        return readonly_storage_root(t->field.object);
    case EXPR_INDEX: {
        Expr *o = t->index.object;
        if ((o->kind == EXPR_FIELD && o->field.fixed_array_type) ||
            (o->type && (o->type->kind == TYPE_STRUCT || o->type->kind == TYPE_FIXED_ARRAY)))
            return readonly_storage_root(o);
        return NULL;
    }
    case EXPR_GUARD:
        return readonly_storage_root(t->guard.body);
    default:
        return NULL;
    }
}

/* Rejects a write into the own storage of the read-only binding `root`, a
 * local or session name (readonly_storage_root), worded for what kind of
 * binding it is. `whole` is a reassignment of the name itself; otherwise the
 * write lands in a field or element, and the message says those are part of
 * the value. Reassignment and a field write are one rule (spec: "What a `let`
 * freezes"), so they share the wording. A constant root has its own
 * (report_constant_write). */
static void report_readonly_binding_write(SrcLoc loc, Expr *root, bool whole) {
    const char *n = root->ident.name;
    if (root->ident.is_capture)
        diag_error(loc, "cannot change '%s': it is a 'let' of the enclosing function, "
            "read-only in the closure as outside it; declare it 'let mut' to share "
            "it with the closure", n);
    else switch (root->ident.binding_kind) {
    case BIND_PARAM:
        diag_error(loc, "cannot change parameter '%s': a parameter is read-only%s; "
            "shadow it with 'let mut %s = %s' to change a copy",
            n, whole ? "" : ", its fields and elements too", n, n);
        break;
    case BIND_FOR:
        diag_error(loc, "cannot change '%s': a for-loop variable is a read-only copy of "
            "the element; write the element through the slice (%s), or shadow it "
            "with 'let mut %s = %s' to change a copy",
            n, whole ? "xs[i] = v" : "xs[i].f = v", n, n);
        break;
    case BIND_PATTERN:
        diag_error(loc, "cannot change '%s': a pattern binding is a read-only copy of "
            "part of the matched value; shadow it with 'let mut %s = %s' to change a copy",
            n, n, n);
        break;
    default:
        diag_error(loc, "cannot change '%s': it is declared with 'let', so its value "
            "is read-only%s; declare it with 'let mut'",
            n, whole ? "" : ", fields and elements included");
        break;
    }
}

/* Rejects a write into a constant's own storage (a `let` outside a
 * function), named bare or qualified, in the same words as a local's. */
static void report_constant_write(SrcLoc loc, const char *name, bool whole) {
    diag_error(loc, "cannot change constant '%s': a 'let' outside a function is "
        "read-only%s; declare it with 'let mut' for a writable global",
        name, whole ? "" : ", fields and elements included");
}

/* Does the storage `e` names lie behind a read-only reference? The path goes
 * back through the value fields, tuple elements and inline-array elements that
 * lie in the same memory, to the pointer or slice that reaches it, whose type
 * says whether that memory may be written. `const` covers one reference: what
 * it was itself read from does not matter (spec: "How far `const` reaches"). A
 * path that crosses no reference is in a binding's own bytes, which
 * readonly_storage_root judges. */
static bool is_write_through_const_type(Expr *target) {
    if (!target) return false;
    switch (target->kind) {
    case EXPR_UNARY_PREFIX:
        return target->unary_prefix.op == TOK_STAR && type_is_const(target->unary_prefix.operand->type);
    case EXPR_DEREF_FIELD:
        return type_is_const(target->field.object->type);
    case EXPR_FIELD: {
        Type *ot = target->field.object->type;
        if (ot && ot->kind == TYPE_POINTER) return ot->is_const;   /* `.` on a pointer */
        return is_write_through_const_type(target->field.object);
    }
    case EXPR_INDEX: {
        /* An inline array is viewed as a slice whose constness is already the
         * path's; a tuple is a value in the same memory. */
        Type *ot = target->index.object->type;
        if (ot && ot->kind == TYPE_STRUCT) return is_write_through_const_type(target->index.object);
        return type_is_const(ot);
    }
    case EXPR_GUARD:
        return is_write_through_const_type(target->guard.body);
    default:
        return false;
    }
}

/* Provenance of the storage an lvalue names: where a write to it lands, and
 * equally where its address points (`&lv`). Walks the lvalue path (field /
 * index / deref / deref-field) down to the root so the escape check can ask
 * one question of any target shape ("does this storage outlive the stack
 * frame?") instead of pattern-matching a single shape. Reads the propagated
 * `prov` already computed on each sub-expr:
 *   *p          -> where p points        (p's prov)
 *   p.field     -> the struct p points at (p's prov; p a pointer)
 *   obj.field   -> obj's own storage      (recurse)
 *   obj[i]      -> for a slice or pointer, the buffer it views (obj's prov);
 *                  for a tuple held by value, obj's own storage (recurse)
 *   ident       -> stack for a local, static for a global
 * A loaded-through-unknown pointer (e.g. **pp, or *param) yields PROV_UNKNOWN,
 * which the callers treat leniently, as the analysis does every
 * unknown-provenance pointer. */
static Provenance lvalue_storage_prov(Expr *target) {
    if (!target) return PROV_UNKNOWN;
    switch (target->kind) {
    case EXPR_IDENT:
        return target->ident.is_local ? prov_stack_at(target->ident.binding_loop_level)
                                      : PROV_STATIC;
    case EXPR_UNARY_PREFIX:
        if (target->unary_prefix.op == TOK_STAR)
            return target->unary_prefix.operand->prov;
        return PROV_UNKNOWN;
    case EXPR_DEREF_FIELD:
        return target->field.object->prov;
    case EXPR_FIELD:
        return lvalue_storage_prov(target->field.object);
    case EXPR_INDEX: {
        /* Indexing a slice or pointer reaches the buffer it views. A tuple is
         * indexed like a struct is fielded: the element lives inside the
         * tuple's own storage, whose provenance its value does not carry (a
         * local tuple's `prov` is UNKNOWN, not STACK). */
        Type *ot = target->index.object->type;
        if (ot && ot->kind == TYPE_STRUCT)
            return lvalue_storage_prov(target->index.object);
        return target->index.object->prov;
    }
    case EXPR_GUARD:
        return lvalue_storage_prov(target->guard.body);
    default:
        return PROV_UNKNOWN;
    }
}

/* ---- Generic body validation after type variable resolution ---- */

/* Which of a generic's type parameters its parameter types name
 * (fgi_mark_var marks them). */
typedef struct { const char **params; bool *seen; int n; } FgiSeen;
static void fgi_mark_var(const char *name, uint8_t kind, void *ctx) {
    (void)kind;
    FgiSeen *f = ctx;
    for (int i = 0; i < f->n; i++)
        if (f->params[i] == name || strcmp(f->params[i], name) == 0) f->seen[i] = true;
}

/* Format "func_name(param_type1, param_type2)" for generic validation error messages.
 * Shows concrete parameter types (after substitution), not type variable bindings. */
static const char *fmt_generic_inst(const char *func_name, Arena *arena,
    Type *func_type, const char **type_params, Type **bindings, int ntp)
{
    char *buf = NULL;
    #define FGI_APPEND(...) (buf = str_appendf(buf, __VA_ARGS__))
    FGI_APPEND("%s", func_name);
    /* Spell the full binding list, "f<3>(...)", when the parameter types do
     * not show every binding: a const argument, or a type parameter only the
     * body uses (`<'a>() -> default('a)`). A type-only instantiation is
     * otherwise spelled by its parameter types alone. */
    {
        bool spell = false;
        for (int i = 0; i < ntp; i++)
            if (bindings[i] && type_is_const_arg(bindings[i])) spell = true;
        if (!spell && ntp > 0 && func_type && func_type->kind == TYPE_FUNC) {
            bool *seen = calloc((size_t)ntp, sizeof(bool));
            FgiSeen f = { type_params, seen, ntp };
            for (int i = 0; i < func_type->func.param_count; i++)
                type_walk_vars(func_type->func.param_types[i], fgi_mark_var, NULL, &f);
            for (int i = 0; i < ntp; i++)
                if (!seen[i]) spell = true;
            free(seen);
        }
        if (spell) {
            FGI_APPEND("<");
            for (int i = 0; i < ntp; i++) {
                if (i > 0) FGI_APPEND(", ");
                FGI_APPEND("%s", bindings[i] ? type_name(bindings[i]) : "?");
            }
            FGI_APPEND(">");
        }
    }
    FGI_APPEND("(");
    if (func_type && func_type->kind == TYPE_FUNC) {
        for (int i = 0; i < func_type->func.param_count; i++) {
            if (i > 0) FGI_APPEND(", ");
            Type *pt = type_substitute(arena, func_type->func.param_types[i],
                type_params, bindings, ntp);
            FGI_APPEND("%s", type_name(pt));
        }
    }
    FGI_APPEND(")");
    #undef FGI_APPEND
    const char *result = arena_strdup(arena, buf, (int)strlen(buf));
    free(buf);
    return result;
}

/* Depth backstop for infinite generic instantiation. A divergent generic
 * function instantiates itself with an ever-deeper type argument:
 * f(wrap{v=x}) forces f<wrap<'a>> -> f<wrap<wrap<'a>>> -> ..., naming an infinite
 * family of monomorphized copies. Unlike option-wrapped divergence (caught later
 * by monomorph.c's cap), a user struct/union wrapper produces a recursive call
 * inside a function body, which monomorphization would not catch (the inferred
 * call carries no explicit type args). We catch it here, at the cross-body
 * descent that already walks these growing instantiations, the moment a
 * binding's structural depth exceeds anything a finite program reaches. Uses
 * the same "infinite generic instantiation" wording as the monomorph.c guards. */
#define GEN_INST_DEPTH_MAX 64

/* The per-instance check of generic function bodies keeps one graph for all
 * of pass2: a node for each instance it has met and, once an instance's body
 * has been walked, the generic calls that body makes (its edges). Each call
 * with concrete arguments in checked code (an entry) starts a run, a
 * breadth-first walk from the entry's instance over those it leads to, out
 * to MONO_MAX_CHAIN_DEPTH calls, so each is reached by its shortest chain
 * from the entry. A body is walked once; a later run follows the edges it
 * recorded, and walks it again only if it failed a check, so that every
 * entry leading to the failure reports it with its own chain. An instance
 * from which a run passed everywhere and reached the end of every chain is
 * clean, and later runs stop at it.
 *
 * A run leaves an instance it reaches past the depth limit unwalked (cut).
 * Another entry may lead to the same instance in fewer steps, and
 * monomorphization measures the depth from the nearest; but an instance no
 * run has walked once every body is checked is past the limit from every
 * entry, the chain monomorphization would reject, and pass2 reports it in
 * the same words (report_endless_chains). */

/* A generic call in a walked body: the instance it makes and where. */
typedef struct { int to; SrcLoc site; } GenEdge;

typedef struct {
    const char *key;        /* the instance's mangled name (interned) */
    Symbol *sym;            /* the generic function */
    Type **bindings;        /* its arguments, one per type parameter */
    Type *fn_type;          /* the generic's signature, for desc */
    const char *desc;       /* "inner(i32)", made when a message first needs it (frame_desc) */
    GenEdge *edges;
    int edge_n, edge_cap;
    int stamp;              /* the last run that reached it */
    bool walked;            /* its body has been walked: its edges are complete */
    bool failed;            /* its body failed a check */
    bool clean;             /* it and all it leads to passed, every chain to its end */
    const InstFrame *cut;   /* the first chain that reached it past the limit */
} GenNode;

typedef struct GenGraph {
    GenNode *nodes;
    int node_n, node_cap;
    int *index;             /* open-addressed, key to node; -1 is empty */
    int index_cap;
    int runs;               /* the stamp of the last run */
    int queued;             /* nodes some run has queued: the instances pass2 checks */
    bool too_many;          /* MONO_MAX_INSTANCES reported; nothing more is checked */
    SymbolTable *symtab;    /* for per-instance type queries (operands, sizes) */
    InternTable *intern;    /* for instance names */
    Arena *arena;           /* for descriptions */
} GenGraph;

/* A node a run has yet to walk, `depth` calls from the entry. */
typedef struct { int node; const InstFrame *frame; int depth; } GenPending;

/* One run: its queue holds each node it reaches, once, in the order reached.
 * `ok` says everything it reached passed, `cut` that some chain ran past the
 * limit (or was stopped), so what it reached is not known clean. */
typedef struct {
    GenGraph *g;
    int stamp;
    GenPending *queue;
    int queue_n, queue_cap;
    bool ok;
    bool cut;
    bool inf_reported;      /* the growing-type-argument error, once per run */
} GenRun;

/* The deepest nesting among an instantiation's type arguments. */
static int inst_arg_depth(Type **bindings, int n) {
    int depth = 0;
    for (int i = 0; i < n; i++) {
        int d = type_arg_depth(bindings[i]);
        if (d > depth) depth = d;
    }
    return depth;
}

/* One frame of a generic-instantiation chain: a concrete instantiation and the
 * call site that required it. Linked outward via `parent` (NULL at the entry
 * call). Frames are in the arena: a cut node keeps the one that reached it
 * until pass2 ends. */
struct InstFrame {
    SrcLoc site;                    /* the call expression that triggered this instantiation */
    const struct InstFrame *parent; /* enclosing instantiation, NULL at the entry */
    GenGraph *g;
    int node;                       /* the instantiation's GenNode */
};

/* The frame's instantiation as messages spell it, "inner(i32)". */
static const char *frame_desc(const InstFrame *f) {
    GenNode *n = &f->g->nodes[f->node];
    if (!n->desc)
        n->desc = fmt_generic_inst(n->sym->name, f->g->arena, n->fn_type,
                                   n->sym->type_params, n->bindings, n->sym->type_param_count);
    return n->desc;
}

/* The entry (outermost) frame; its site is the user's actionable call. */
static const InstFrame *inst_frame_root(const InstFrame *f) {
    while (f->parent) f = f->parent;
    return f;
}

/* Emit a diagnostic for an error found while validating a generic instantiation
 * (with a NULL frame, a plain diagnostic at `err_loc`). The head line is
 *   "in <innermost> at <err>: <message>"
 * and when the failing instantiation was reached transitively, every enclosing
 * instantiation and the site that required it follows on its own continuation
 * line, so the whole chain is visible. The primary location is the outermost
 * (entry) call site, the user's actionable code. */
static void gen_inst_diag(const InstFrame *frame, SrcLoc err_loc, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = str_vsprintf(fmt, ap);
    va_end(ap);

    if (!frame) {
        /* Not inside an instantiation: report at the error itself. */
        diag_error(err_loc, "%s", msg);
        free(msg);
        return;
    }

    SrcLoc primary = inst_frame_root(frame)->site;

    char *buf = str_sprintf("in %s", frame_desc(frame));
    if (err_loc.line)               /* the body of `hash` or `compare` has no lines */
        buf = str_appendf(buf, " at %d:%d", err_loc.line, err_loc.col);
    buf = str_appendf(buf, ": %s", msg);
    free(msg);
    /* When it was reached transitively, one continuation per frame, innermost
     * first. Grown to fit: chains can be deep, and truncating would drop the
     * outermost frames, which are the actionable ones. */
    for (const InstFrame *f = frame->parent ? frame : NULL; f; f = f->parent) {
        const char *fn = f->site.filename ? f->site.filename : diag_filename();
        buf = str_appendf(buf, "\n    %s instantiated at %s:%d:%d",
                          frame_desc(f), fn, f->site.line, f->site.col);
    }
    diag_error(primary, "%s", buf);
    free(buf);
}

/* Per-instance validation of a type in a generic body: substitute the concrete
 * bindings, surface any const-expression evaluation failure, and check the
 * folded sizes and where void stands. */
static bool check_inst_type(const InstFrame *frame, Arena *arena,
                                    SymbolTable *symtab, Type *t,
                                    const char **type_params, Type **bindings,
                                    int ntp, SrcLoc loc) {
    if (!t) return true;
    Type *conc = type_substitute(arena, t, type_params, bindings, ntp);
    SrcLoc eloc = {0};
    const char *emsg = const_eval_take_error(&eloc);
    if (emsg) {
        gen_inst_diag(frame, eloc.filename ? eloc : loc, "%s", emsg);
        return false;
    }
    return check_inst_sizes_in(symtab, arena, conc, frame, loc);
}

/* One per-instance validation of a generic body: the concrete bindings it is
 * checked under, the chain of instantiations that led to it (`depth` calls
 * long), and whether it has passed so far. `record` says this is the first
 * walk of the instance's body (GenNode `node`), which records its edges. */
typedef struct {
    Arena *arena;
    const char **type_params;
    Type **bindings;
    int ntp;
    const InstFrame *frame;
    bool ok;
    GenRun *run;
    int depth;
    int node;
    bool record;
} GenericCheck;

static void validate_generic_expr(Expr *e, void *check);
static void check_generic_signature(const Type *fn_type, SrcLoc loc, GenericCheck *gc);
static bool void_reported(const GenericCheck *gc);

/* widened_int_quotient's type test for a generic instance: `ud` is the
 * GenericCheck whose bindings give the node's type. */
static bool generic_is_int(Type *t, void *ud) {
    GenericCheck *gc = ud;
    return type_is_integer(type_substitute(gc->arena, t, gc->type_params, gc->bindings, gc->ntp));
}

/* The operators whose operands must have an order. */
static bool op_orders(TokenKind op) {
    return op == TOK_LT || op == TOK_GT || op == TOK_LTEQ || op == TOK_GTEQ || op == TOK_COMPARE;
}

static bool type_is_c_union(const Type *t) {
    return t->kind == TYPE_STRUCT && t->struc.is_c_union;
}

typedef struct {
    SymbolTable *symtab;
    Arena *arena;
    char **names;       /* the structs and unions walked, by mangled name */
    int count, cap;
} OrderWalk;

static Type *unordered_part_in(Type *t, OrderWalk *w) {
    switch (t->kind) {
    case TYPE_FUNC: case TYPE_C_FUNC:
        return t;
    case TYPE_SLICE:       return unordered_part_in(t->slice.elem, w);
    case TYPE_FIXED_ARRAY: return unordered_part_in(t->fixed_array.elem, w);
    case TYPE_OPTION:      return unordered_part_in(t->option.inner, w);
    case TYPE_RESULT:      return unordered_part_in(t->result.inner, w);
    case TYPE_STRUCT: case TYPE_UNION: case TYPE_STUB:
        break;
    CASE_TYPE_PRIMITIVES:
    case TYPE_POINTER:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        return NULL;
    }
    if (type_is_c_union(t)) return t;
    /* A slice field can lead back to its own struct, or on through ever new
     * instances, a family monomorphization rejects. */
    if (w->count >= INST_SIZE_WALK_MAX) return NULL;
    char *name = mangle_type_name(t);
    for (int i = 0; i < w->count; i++)
        if (strcmp(w->names[i], name) == 0) {
            free(name);
            return NULL;
        }
    DA_APPEND(w->names, w->count, w->cap, name);
    if (t->kind == TYPE_STUB) {
        Symbol *sym = symtab_lookup(w->symtab, t->stub.name);
        if (!sym || !sym->type) return NULL;
        t = sym->is_generic ? type_substitute(w->arena, sym->type, sym->type_params,
                                              t->stub.type_args, t->stub.type_arg_count)
                            : sym->type;
        if (type_is_c_union(t)) return t;
    }
    Type *part = NULL;
    if (t->kind == TYPE_STRUCT)
        for (int i = 0; i < t->struc.field_count && !part; i++)
            part = unordered_part_in(t->struc.fields[i].type, w);
    else if (t->kind == TYPE_UNION)
        for (int i = 0; i < t->unio.variant_count && !part; i++)
            if (t->unio.variants[i].payload)
                part = unordered_part_in(t->unio.variants[i].payload, w);
    return part;
}

/* The type that keeps values of type `t` from having an order: `t` itself or
 * one its values hold, a function or a C union; NULL when `<` works on them. */
static Type *unordered_part(SymbolTable *symtab, Arena *arena, Type *t) {
    OrderWalk w = { .symtab = symtab, .arena = arena };
    Type *part = unordered_part_in(t, &w);
    for (int i = 0; i < w.count; i++) free(w.names[i]);
    free(w.names);
    return part;
}

/* The operand rule for a binary operator, shared by the type checker and the
 * per-instance check of generic bodies. Pointer arithmetic (`p + n`, `p - q`)
 * is the type checker's own addition: arithmetic in a generic body is
 * numeric-only. Returns NULL when lt and rt qualify, else the diagnostic
 * (malloc'd). Qualifying numeric operands may still need widening to their
 * common type. */
static char *binary_operand_error(SymbolTable *symtab, Arena *arena, TokenKind op,
                                  Type *lt, Type *rt) {
    bool arith = op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR ||
                 op == TOK_SLASH || op == TOK_PERCENT;
    bool bitwise = op == TOK_AMP || op == TOK_PIPE || op == TOK_CARET;
    bool shift = op == TOK_LTLT || op == TOK_GTGT;
    bool ordering = op_orders(op);
    bool mismatch = !type_eq(lt, rt) && !type_common_numeric(lt, rt);

    /* Enums are not numeric; say how to get the number out. */
    if ((arith || bitwise || shift) && (lt->kind == TYPE_ENUM || rt->kind == TYPE_ENUM)) {
        Type *et = lt->kind == TYPE_ENUM ? lt : rt;
        return str_sprintf("enum '%s' is not numeric; cast out first: (%s) x",
                           type_name(et), type_name(type_enum_underlying(et)));
    }
    if (arith) {
        if (!type_is_numeric(lt) || !type_is_numeric(rt))
            return str_sprintf("arithmetic requires numeric operands, got %s and %s",
                               type_name(lt), type_name(rt));
        if (op == TOK_PERCENT && (type_is_float(lt) || type_is_float(rt)))
            return str_sprintf("%% requires integer operands, got %s and %s",
                               type_name(lt), type_name(rt));
        return mismatch ? str_sprintf("type mismatch: %s vs %s", type_name(lt), type_name(rt))
                        : NULL;
    }
    if ((op == TOK_EQEQ || op == TOK_BANGEQ || ordering) &&
        (lt->kind == TYPE_VOID || lt->kind == TYPE_NEVER) && lt->kind == rt->kind)
        return str_sprintf("cannot compare expressions that have no value (type %s)",
                           type_name(lt));
    if (op == TOK_EQEQ || op == TOK_BANGEQ)
        return mismatch ? str_sprintf("comparison type mismatch: %s vs %s",
                                      type_name(lt), type_name(rt))
                        : NULL;
    if (ordering) {
        if (mismatch)
            return str_sprintf("comparison type mismatch: %s vs %s",
                               type_name(lt), type_name(rt));
        Type *part = unordered_part(symtab, arena, lt);
        if (!part) return NULL;
        const char *why = type_is_c_union(part) ? "it is not known which field of a C union is in use"
                                                : "a function is before or after no other";
        return part == lt ? str_sprintf("%s has no order: %s", type_name(lt), why)
                          : str_sprintf("%s has no order, since it holds %s: %s", type_name(lt),
                                        type_name(part), why);
    }
    if (op == TOK_AMPAMP || op == TOK_PIPEPIPE)
        return type_eq(lt, type_bool()) && type_eq(rt, type_bool()) ? NULL
            : str_sprintf("logical operator requires bool operands");
    if (bitwise) {
        if (!type_is_integer(lt) || !type_is_integer(rt))
            return str_sprintf("bitwise operator requires integer operands");
        return mismatch ? str_sprintf("type mismatch: %s vs %s", type_name(lt), type_name(rt))
                        : NULL;
    }
    if (shift)
        return type_is_integer(lt) && type_is_integer(rt) ? NULL
            : str_sprintf("shift requires integer operands");
    return str_sprintf("unsupported binary operator");
}

/* A binary operation deferred at template time because an operand's type
 * involves type variables: apply the operator's rule to the concrete types.
 * The generic body has already given the operation a type (bool for a
 * comparison, the type variable otherwise), so an instance is also rejected
 * when the rule would give it a different one: `x + 300` is i32 when x is a
 * u8, and computing it as a u8 would silently narrow the result. */
static void check_generic_binary(Expr *e, GenericCheck *gc) {
    Type *lt_raw = e->binary.left->type;
    Type *rt_raw = e->binary.right->type;
    if (!lt_raw || !rt_raw) return;
    if (!type_contains_type_var(lt_raw) && !type_contains_type_var(rt_raw)) return;
    if (void_reported(gc)) return;

    TokenKind op = e->binary.op;
    Type *lt = type_substitute(gc->arena, lt_raw, gc->type_params, gc->bindings, gc->ntp);
    Type *rt = type_substitute(gc->arena, rt_raw, gc->type_params, gc->bindings, gc->ntp);
    char *err = binary_operand_error(gc->run->g->symtab, gc->arena, op, lt, rt);
    if (err) {
        gen_inst_diag(gc->frame, e->loc, "%s", err);
        free(err);
        gc->ok = false;
        return;
    }

    bool shift = op == TOK_LTLT || op == TOK_GTGT;
    bool widens = op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR || op == TOK_SLASH ||
                  op == TOK_PERCENT || op == TOK_AMP || op == TOK_PIPE || op == TOK_CARET;
    if (!shift && !widens) return;   /* comparisons and logic yield bool either way */
    Type *actual = shift || type_eq(lt, rt) ? lt : type_common_numeric(lt, rt);
    Type *promised = type_substitute(gc->arena, e->type, gc->type_params, gc->bindings, gc->ntp);
    if (type_eq(actual, promised)) return;

    /* One operand has a concrete type; the other is the type variable the
     * body typed the operation by. */
    Type *fixed = type_contains_type_var(lt_raw) ? rt_raw : lt_raw;
    const char *tv = type_name(e->type);
    if (shift)
        gen_inst_diag(gc->frame, e->loc,
            "a shift has the type of its left operand, %s, but the generic body "
            "gives it type %s (%s here); pass the %s operand in with type %s",
            type_name(actual), tv, type_name(promised), type_name(fixed), tv);
    else
        gen_inst_diag(gc->frame, e->loc,
            "%s and %s widen to %s when %s is %s, but the generic body gives the "
            "result type %s; pass the %s operand in with type %s",
            type_name(lt_raw), type_name(rt_raw), type_name(actual), tv,
            type_name(promised), tv, type_name(fixed), tv);
    gc->ok = false;
}

/* The operand rule for a prefix `-`, `~` or `!`, shared by the type checker
 * and the per-instance check of generic bodies. Returns NULL when `ot`
 * qualifies, else the diagnostic (malloc'd). */
static char *unary_operand_error(TokenKind op, Type *ot) {
    if (ot->kind == TYPE_ENUM)
        return str_sprintf("enum '%s' is not numeric; cast out first: (%s) x",
                           type_name(ot), type_name(type_enum_underlying(ot)));
    switch (op) {
    case TOK_MINUS:
        /* Negation is defined only for signed integers and floats; an
         * unsigned operand has no representable negative and would silently
         * wrap (the literal path already rejects `-5u32`). */
        if (!type_is_signed(ot) && !type_is_float(ot))
            return str_sprintf("unary minus requires a signed integer or float "
                               "operand, got %s", type_name(ot));
        return NULL;
    case TOK_TILDE:
        if (!type_is_integer(ot))
            return str_sprintf("bitwise not requires integer operand, got %s",
                               type_name(ot));
        return NULL;
    case TOK_BANG:
        if (!type_eq(ot, type_bool()))
            return str_sprintf("unary ! requires bool operand, got %s", type_name(ot));
        return NULL;
    default:
        return NULL;
    }
}

/* A unary minus or bitwise not on a type-variable operand, judged by the
 * concrete rule under this instance. */
static void check_generic_unary(Expr *e, GenericCheck *gc) {
    Type *ot_raw = e->unary_prefix.operand->type;
    if (!ot_raw || !type_contains_type_var(ot_raw)) return;
    TokenKind op = e->unary_prefix.op;
    if (op != TOK_MINUS && op != TOK_TILDE) return;
    Type *ot = type_substitute(gc->arena, ot_raw, gc->type_params, gc->bindings, gc->ntp);
    char *msg = unary_operand_error(op, ot);
    if (msg) {
        gen_inst_diag(gc->frame, e->loc, "%s", msg);
        free(msg);
        gc->ok = false;
    }
}

/* A property of a type variable ('a.nan, 'a.min, ...) must exist on the
 * concrete type. */
static void check_generic_type_property(Expr *e, GenericCheck *gc) {
    if (e->field.object->kind != EXPR_TYPE_VAR_REF) return;
    const char *tv_name = e->field.object->type_var_ref.name;
    const char *prop = e->field.name;
    Type *concrete = NULL;
    for (int i = 0; i < gc->ntp; i++) {
        if (gc->type_params[i] == tv_name || strcmp(gc->type_params[i], tv_name) == 0) {
            concrete = gc->bindings[i];
            break;
        }
    }
    if (!concrete) return;
    if (!type_property_type(concrete, prop)) {
        gen_inst_diag(gc->frame, e->loc, "type '%s' has no property '%s'",
            type_name(concrete), prop);
        gc->ok = false;
    }
}

/* A const param in expression position behaves as an i32 literal, so the
 * bound value must fit. */
static void check_generic_const_param(Expr *e, GenericCheck *gc) {
    if (!e->type_var_ref.is_const_param) return;
    for (int i = 0; i < gc->ntp; i++) {
        if (gc->type_params[i] != e->type_var_ref.name) continue;
        Type *b = gc->bindings[i];
        if (b && b->kind == TYPE_CONST_INT) {
            int64_t v = b->const_int.value;
            if (v < INT32_MIN || v > INT32_MAX) {
                gen_inst_diag(gc->frame, e->loc,
                    "const parameter %s = %lld does not fit i32 in expression position "
                    "(a const parameter is an i32 where it is read as a value; a value "
                    "this large is usable only in a type or size position)",
                    e->type_var_ref.name, (long long)v);
                gc->ok = false;
            }
        } else if (b && b->kind != TYPE_TYPE_VAR && b->kind != TYPE_CONST_EXPR) {
            /* Backstop: bound to a type. The call-site kind gate normally
             * catches this; this keeps any case it misses from reaching
             * codegen. */
            gen_inst_diag(gc->frame, e->loc,
                "const parameter %s is bound to a type (%s), not a constant",
                e->type_var_ref.name, type_name(b));
            gc->ok = false;
        }
        return;
    }
}

/* A slice literal's size deferred at template time (it uses const generic
 * params) is folded and checked per instance. */
static void check_generic_array_size(Expr *e, GenericCheck *gc) {
    if (!e->array_lit.size_expr || e->array_lit.size_expr->kind == EXPR_INT_LIT) return;
    Type wrapper = {0};
    wrapper.kind = TYPE_CONST_EXPR;
    wrapper.const_expr.expr = e->array_lit.size_expr;
    int64_t sz;
    if (const_type_eval(&wrapper, gc->type_params, gc->bindings, gc->ntp, &sz)) {
        char *msg = static_length_error("slice literal length", sz, false);
        if (msg) {
            gen_inst_diag(gc->frame, e->array_lit.size_expr->loc, "%s", msg);
            free(msg);
            gc->ok = false;
        } else if (e->array_lit.elem_count > 0 &&
                   (int64_t)e->array_lit.elem_count != sz) {
            gen_inst_diag(gc->frame, e->loc,
                "slice literal has %d element%s but its len is %lld",
                e->array_lit.elem_count,
                e->array_lit.elem_count == 1 ? "" : "s", (long long)sz);
            gc->ok = false;
        }
    } else {
        SrcLoc eloc = {0};
        const char *emsg = const_eval_take_error(&eloc);
        if (emsg) {
            gen_inst_diag(gc->frame, eloc.filename ? eloc : e->loc, "%s", emsg);
            gc->ok = false;
        }
    }
}

static unsigned gen_slot(const GenGraph *g, const char *key) {
    uint64_t h = (uint64_t)(uintptr_t)key * 0x9e3779b97f4a7c15u;
    return (unsigned)(h >> 32) & (unsigned)(g->index_cap - 1);
}

/* The node for the instance of generic function `sym` at `bindings`, made
 * the first time it is met (`fn_type` is the generic's signature, for its
 * description). */
static int gen_node(GenGraph *g, Symbol *sym, Type **bindings, Type *fn_type) {
    int ntp = sym->type_param_count;
    const char *key = mangle_generic_name(g->intern, mono_fn_base_name(sym), bindings, ntp);
    unsigned mask = (unsigned)(g->index_cap - 1);
    if (g->index_cap)
        for (unsigned s = gen_slot(g, key); g->index[s] >= 0; s = (s + 1) & mask)
            if (g->nodes[g->index[s]].key == key) return g->index[s];

    if ((g->node_n + 1) * 2 > g->index_cap) {
        int cap = g->index_cap ? g->index_cap * 2 : 64;
        free(g->index);
        g->index = xmalloc(sizeof(int) * (size_t)cap);
        memset(g->index, -1, sizeof(int) * (size_t)cap);
        g->index_cap = cap;
        mask = (unsigned)(cap - 1);
        for (int k = 0; k < g->node_n; k++) {
            unsigned s = gen_slot(g, g->nodes[k].key);
            while (g->index[s] >= 0) s = (s + 1) & mask;
            g->index[s] = k;
        }
    }
    GenNode n = { .key = key, .sym = sym, .bindings = bindings, .fn_type = fn_type };
    DA_APPEND(g->nodes, g->node_n, g->node_cap, n);
    unsigned s = gen_slot(g, key);
    while (g->index[s] >= 0) s = (s + 1) & mask;
    g->index[s] = g->node_n - 1;
    return g->node_n - 1;
}

/* Reach node `to` in `run` by the call at `site`, from the instance `depth`
 * calls from the entry whose frame is `from` (NULL and -1 for the entry
 * itself): queue it unless the run has it or it is clean, and cut it past
 * the depth limit. */
static void gen_reach(GenRun *run, Arena *arena, int to, SrcLoc site,
                      const InstFrame *from, int depth) {
    GenGraph *g = run->g;
    GenNode *n = &g->nodes[to];
    if (n->stamp == run->stamp || n->clean) return;
    if (g->too_many) { run->cut = true; return; }
    InstFrame *f = arena_alloc(arena, sizeof *f);
    *f = (InstFrame){ site, from, g, to };
    if (depth + 1 > MONO_MAX_CHAIN_DEPTH) {
        if (!n->cut) n->cut = f;
        run->cut = true;
        return;
    }
    if (n->stamp == 0 && ++g->queued > MONO_MAX_INSTANCES) {
        g->too_many = true;
        mono_report_too_many(n->sym->decl->loc, n->sym->decl->let.name);
        run->ok = false;
        run->cut = true;
        return;
    }
    n->stamp = run->stamp;
    GenPending p = { to, f, depth + 1 };
    DA_APPEND(run->queue, run->queue_n, run->queue_cap, p);
}

static void validate_generic_use(Symbol *callee, Type **type_args, Type *fn_type, SrcLoc loc,
                                 GenericCheck *gc);

/* Transitive validation: when a call targets another generic function,
 * propagate the concrete bindings into the callee's body so that an
 * unsupported operation on the instantiated type is reported at the
 * originating call site rather than leaking to the C compiler. (A generic
 * that fails only for some types would otherwise type-check at its own
 * definition but emit invalid C when reached through a wrapper.) The
 * callee's instance is reached in the run (gen_reach), and the call recorded
 * as an edge of this one's. */
static void validate_generic_callee(Expr *e, GenericCheck *gc) {
    Symbol *callee = e->call.resolved_callee;
    /* A call whose arguments are concrete where it is written was registered
     * and checked as an entry of its own (check_generic_call). */
    if (!callee || !callee->is_generic || callee->type_param_count == 0 ||
        !callee->decl || callee->decl->kind != DECL_LET || !callee->decl->let.init ||
        callee->decl->let.init->kind != EXPR_FUNC || e->call.mangled_name ||
        !e->call.type_args || e->call.type_arg_count != callee->type_param_count ||
        void_reported(gc))
        return;
    validate_generic_use(callee, e->call.type_args, e->call.func ? e->call.func->type : NULL,
                         e->loc, gc);
}

/* The instance of generic function `callee` that a walked body uses at `loc`,
 * with `type_args` in terms of the body's own variables. */
static void validate_generic_use(Symbol *callee, Type **type_args, Type *fn_type, SrcLoc loc,
                                 GenericCheck *gc) {
    Arena *arena = gc->arena;
    /* The callee's arguments, written or inferred (check_generic_call records
     * both on the call), under this instance's, as monomorphization makes
     * them. Evaluating a const argument can fail here (`g<1 / ('n - 5)>` at
     * 'n = 5). */
    int cntp = callee->type_param_count;
    Type **cbind = arena_alloc(arena, sizeof(Type*) * (size_t) cntp);
    for (int i = 0; i < cntp; i++) {
        cbind[i] = type_substitute(arena, type_args[i], gc->type_params,
                                   gc->bindings, gc->ntp);
        SrcLoc eloc = {0};
        const char *emsg = const_eval_take_error(&eloc);
        if (emsg) {
            gen_inst_diag(gc->frame, eloc.filename ? eloc : loc, "%s", emsg);
            gc->ok = false;
            return;
        }
        if (!cbind[i] || type_is_error(cbind[i]) || type_contains_type_var(cbind[i]))
            return;
    }

    /* Depth backstop: a binding nesting deeper than any finite program
     * would means this generic instantiates itself with an ever-growing
     * type argument: an infinite monomorphized family. Report once (the
     * error keeps codegen from emitting the dangling C such a family
     * produces) and don't descend. */
    int maxd = inst_arg_depth(cbind, cntp);
    if (maxd > GEN_INST_DEPTH_MAX) {
        if (!gc->run->inf_reported) {
            gc->run->inf_reported = true;
            diag_error(inst_frame_root(gc->frame)->site,
                "infinite generic instantiation of '%s': it is instantiated "
                "with an unbounded family of ever-deeper type arguments "
                "(exceeded depth %d). A generic function that calls itself "
                "with a growing type argument (e.g. f(wrap{ v = x }), where "
                "each call wraps the argument in another generic layer) "
                "requires infinitely many monomorphized copies.",
                callee->name, GEN_INST_DEPTH_MAX);
        }
        gc->ok = false;
        return;
    }

    GenGraph *g = gc->run->g;
    int to = gen_node(g, callee, cbind, fn_type);
    if (gc->record) {
        GenEdge edge = { to, loc };
        GenNode *from = &g->nodes[gc->node];
        DA_APPEND(from->edges, from->edge_n, from->edge_cap, edge);
    }
    gen_reach(gc->run, arena, to, loc, gc->frame, gc->depth);
}

/* Walk what `run` has reached, and what that leads to. Each node is walked in
 * the order reached: by its body the first time, or when it failed before (so
 * this entry reports the failure too), and otherwise by following its
 * recorded edges. Returns false if anything it reached failed. */
static bool gen_finish(GenRun *run, Arena *arena) {
    GenGraph *g = run->g;
    for (int qi = 0; qi < run->queue_n; qi++) {
        /* A copy: walking a body can grow (and move) the queue and the nodes. */
        GenPending p = run->queue[qi];
        GenNode *n = &g->nodes[p.node];
        if (n->walked && !n->failed) {
            for (int k = 0; k < n->edge_n; k++) {
                GenEdge edge = g->nodes[p.node].edges[k];
                gen_reach(run, arena, edge.to, edge.site, p.frame, p.depth);
            }
            continue;
        }
        Symbol *sym = n->sym;
        GenericCheck sub = { arena, sym->type_params, n->bindings, sym->type_param_count,
                             p.frame, true, run, p.depth, p.node, !n->walked };
        Expr *fn = sym->decl->let.init;
        check_generic_signature(sym->type, fn->loc, &sub);
        for (int i = 0; i < fn->func.body_count; i++)
            validate_generic_expr(fn->func.body[i], &sub);
        n = &g->nodes[p.node];
        n->walked = true;
        n->failed = !sub.ok;
        if (!sub.ok) run->ok = false;
    }
    if (run->ok && !run->cut)
        for (int qi = 0; qi < run->queue_n; qi++) g->nodes[run->queue[qi].node].clean = true;
    free(run->queue);
    return run->ok;
}

/* Check the instance `root` of a generic function and everything it leads
 * to, for the call at `site` in checked code. */
static bool gen_run(GenGraph *g, Arena *arena, int root, SrcLoc site) {
    GenRun run = { .g = g, .stamp = ++g->runs, .ok = true };
    gen_reach(&run, arena, root, site, NULL, -1);
    return gen_finish(&run, arena);
}

/* Once every body is checked: report the first chain that ran past the depth
 * limit to an instance no run walked (see GenGraph), as monomorphization
 * would, naming the first two instances of its generic on the chain. */
static void report_endless_chains(GenGraph *g) {
    if (g->too_many) return;    /* the runs stopped short; that error stands alone */
    for (int i = 0; i < g->node_n; i++) {
        GenNode *n = &g->nodes[i];
        if (!n->cut || n->walked) continue;
        const InstFrame *first = NULL, *second = NULL;
        for (const InstFrame *f = n->cut->parent; f; f = f->parent) {
            if (g->nodes[f->node].sym != n->sym) continue;
            second = first;
            first = f;
        }
        const char *name = n->sym->decl->let.name;
        int ntp = n->sym->type_param_count;
        char *at = type_inst_display(name, n->bindings, ntp);
        char *from = first ? type_inst_display(name, g->nodes[first->node].bindings, ntp) : NULL;
        char *to = second ? type_inst_display(name, g->nodes[second->node].bindings, ntp) : NULL;
        mono_report_deep_chain(n->sym->decl->loc, name, from, to, at);
        free(at);
        free(from);
        free(to);
        return;
    }
}

/* Free the graph's tables; its descriptions and bindings are in the arena. */
static void gen_graph_free(GenGraph *g) {
    for (int i = 0; i < g->node_n; i++) free(g->nodes[i].edges);
    free(g->nodes);
    free(g->index);
}

/* How a message refers to argument i of the call `e`: `argument 2`, or
 * `argument 'by'` for a named one. In a static buffer. */
static const char *arg_display(const Expr *e, int i) {
    static char buf[128];
    if (e->call.arg_names && e->call.arg_names[i].name)
        snprintf(buf, sizeof buf, "argument '%.100s'", e->call.arg_names[i].name);
    else
        snprintf(buf, sizeof buf, "argument %d", i + 1);
    return buf;
}

/* A call to a function that is not itself generic (a declared function, a
 * function value or an extern): the body skipped the argument check wherever
 * a type variable was involved, so make it for the instance, by the rule the
 * same call with concrete types gets. Generic callees are matched in
 * validate_generic_callee. */
static void check_generic_call_args(Expr *e, GenericCheck *gc) {
    for (int i = 0; i < e->call.arg_count; i++) {
        Type *at_raw = e->call.args[i]->type;
        Type *pt_raw = instance_arg_target(e, i);
        if (!at_raw || !pt_raw) continue;
        if (!type_contains_type_var(at_raw) && !type_contains_type_var(pt_raw)) continue;
        Type *at = type_substitute(gc->arena, at_raw, gc->type_params, gc->bindings, gc->ntp);
        Type *pt = type_substitute(gc->arena, pt_raw, gc->type_params, gc->bindings, gc->ntp);
        if (type_eq(at, pt)) continue;
        /* A value whose type is a type variable names no static function, so
         * it has no C function pointer in any instance. */
        if (type_can_widen(at, pt) && !type_c_func_of(at, pt)) {
            /* The instance widens here, so it refuses an integer quotient
             * as wrap_widen does for the concrete call. */
            const Expr *q = type_is_integer(at) && type_is_float(pt)
                ? widened_int_quotient(e->call.args[i], generic_is_int, gc) : NULL;
            if (q) {
                const char *to = type_name(pt);
                Type *qt = type_substitute(gc->arena, q->type, gc->type_params,
                                           gc->bindings, gc->ntp);
                gen_inst_diag(gc->frame, q->loc, WIDENED_QUOTIENT_MSG,
                              type_name(qt), to, to, to, to);
                gc->ok = false;
            }
            continue;
        }
        gen_inst_diag(gc->frame, e->call.args[i]->loc, "%s: expected %s, got %s",
                      arg_display(e, i), type_name(pt), type_name(at));
        gc->ok = false;
    }
}

/* Whether `t`, a type in the body `gc` walks, is void in this instance. */
static bool is_void_in_instance(Type *t, const GenericCheck *gc) {
    if (!t || t->kind != TYPE_TYPE_VAR) return false;
    return type_substitute(gc->arena, t, gc->type_params, gc->bindings, gc->ntp)->kind == TYPE_VOID;
}

static bool binds_void(const GenericCheck *gc) {
    for (int i = 0; i < gc->ntp; i++)
        if (gc->bindings[i] && gc->bindings[i]->kind == TYPE_VOID) return true;
    return false;
}

/* One misplaced void tends to show at each use of the variable, and in what the
 * body calls with it; the first is reported. */
static bool void_reported(const GenericCheck *gc) {
    return !gc->ok && binds_void(gc);
}

/* The type operand of default, alloc, size_of or align_of: a value type. */
static void check_generic_type_operand(Expr *e, Type *t, GenericCheck *gc) {
    if (void_reported(gc)) return;
    if (is_void_in_instance(t, gc)) {
        gen_inst_diag(gc->frame, e->loc, "%s is void, which is not a value type",
                      t->type_var.name);
        gc->ok = false;
    } else if (!check_inst_type(gc->frame, gc->arena, gc->run->g->symtab, t, gc->type_params,
                                gc->bindings, gc->ntp, e->loc))
        gc->ok = false;
}

/* Whether `child` stands in `parent` where an expression of type void may:
 * as a statement, or as what a construct with statements in it results in. */
static bool may_be_void_in(const Expr *child, const Expr *parent) {
    switch (parent->kind) {
    case EXPR_BLOCK: case EXPR_FUNC: case EXPR_LOOP: case EXPR_FOR: case EXPR_IF:
    case EXPR_RETURN: case EXPR_BREAK: case EXPR_GUARD: case EXPR_DEFER: case EXPR_IGNORE:
        return true;
    case EXPR_MATCH:
        return child != parent->match_expr.subject;
    default:
        return false;
    }
}

typedef struct { GenericCheck *gc; const Expr *parent; } VoidChild;

static void check_void_child(Expr *child, void *check) {
    VoidChild *vc = check;
    if (!vc->gc->ok || !is_void_in_instance(child->type, vc->gc) ||
        may_be_void_in(child, vc->parent))
        return;
    gen_inst_diag(vc->gc->frame, child->loc, "this has no value: its type %s is void",
                  child->type->type_var.name);
    vc->gc->ok = false;
}

/* `ok(_)` looks at no payload, so it matches the ok of a void! too. */
static void check_void_pattern(Pattern *p, void *check) {
    GenericCheck *gc = check;
    if (!gc->ok) return;
    if (p->kind == PAT_OK && p->some_pat.inner && p->some_pat.inner->kind != PAT_WILDCARD &&
        is_void_in_instance(p->some_pat.ok_type, gc)) {
        gen_inst_diag(gc->frame, p->loc, "ok has no payload to match: %s is void; "
            "write ok(_), which matches with or without one", p->some_pat.ok_type->type_var.name);
        gc->ok = false;
        return;
    }
    pattern_for_each_child(p, check_void_pattern, check);
}

/* In an instance with void for a type variable, refuse at `e` what the same
 * code written with void would be refused: a type that needs a value type
 * there, an operand with no value, and a pattern for a payload ok lacks. */
static void check_generic_void(Expr *e, GenericCheck *gc) {
    if (!gc->ok || !binds_void(gc)) return;
    /* A name's type is judged where the name is declared. */
    if (e->type && type_contains_type_var(e->type) && e->kind != EXPR_IDENT &&
        !(e->kind == EXPR_FIELD && e->field.resolved_member) &&
        !check_inst_type(gc->frame, gc->arena, gc->run->g->symtab, e->type, gc->type_params,
                         gc->bindings, gc->ntp, e->loc)) {
        gc->ok = false;
        return;
    }
    VoidChild vc = { gc, e };
    expr_for_each_child(e, check_void_child, &vc);
    if (e->kind == EXPR_MATCH)
        for (int i = 0; i < e->match_expr.arm_count; i++)
            check_void_pattern(e->match_expr.arms[i].pattern, gc);
}

/* The same for the parameters and return type of the instance `gc` checks. */
static void check_generic_signature(const Type *fn_type, SrcLoc loc, GenericCheck *gc) {
    if (!fn_type || !binds_void(gc)) return;
    for (int i = 0; i <= fn_type->func.param_count && gc->ok; i++) {
        bool is_ret = i == fn_type->func.param_count;
        Type *t = is_ret ? fn_type->func.return_type : fn_type->func.param_types[i];
        if (!is_ret && is_void_in_instance(t, gc)) {
            gen_inst_diag(gc->frame, loc, "parameter %d is void, which is not a value type", i + 1);
            gc->ok = false;
        } else if (!check_inst_type(gc->frame, gc->arena, gc->run->g->symtab, t,
                                    gc->type_params, gc->bindings, gc->ntp, loc))
            gc->ok = false;
    }
}

/* Walk a generic function body under concrete type bindings and validate the
 * operations that were deferred during template type-checking: operators and
 * properties on type variables, const params read as values, sizes that use
 * const params, and calls into other generic functions. Children are checked
 * first, so inner errors are reported before outer ones. */
static void validate_generic_expr(Expr *e, void *check) {
    GenericCheck *gc = check;
    switch (e->kind) {
    case EXPR_STATIC_ASSERT:
        return;   /* judged per instance in mono_register */
    case EXPR_ARRAY_LIT:
        /* The size is a const expression, not a value, so it is not walked. */
        for (int i = 0; i < e->array_lit.elem_count; i++)
            validate_generic_expr(e->array_lit.elems[i], gc);
        check_generic_array_size(e, gc);
        return;
    case EXPR_FUNC:
        /* In a parameter's default, judged for a call that uses it: a
         * function of its own, given the types this one has. */
        if (e->func.default_fn) {
            Symbol *fn = e->func.default_fn;
            Type **args = arena_alloc(gc->arena, sizeof(Type *) * (size_t)fn->type_param_count);
            for (int i = 0; i < fn->type_param_count; i++)
                args[i] = type_type_var(gc->arena, fn->type_params[i]);
            validate_generic_use(fn, args, e->type, e->loc, gc);
            return;
        }
        break;
    case EXPR_FN_INST:
        if (!e->fn_inst.mangled_name)
            validate_generic_use(e->fn_inst.sym, e->fn_inst.type_args,
                                 e->fn_inst.sym->decl->let.init->type, e->loc, gc);
        return;
    default:
        break;
    }
    expr_for_each_child(e, validate_generic_expr, check);
    check_generic_void(e, gc);
    switch (e->kind) {
    case EXPR_BINARY:       check_generic_binary(e, gc); break;
    case EXPR_UNARY_PREFIX: check_generic_unary(e, gc); break;
    case EXPR_FIELD:
    case EXPR_DEREF_FIELD:  check_generic_type_property(e, gc); break;
    case EXPR_TYPE_VAR_REF: check_generic_const_param(e, gc); break;
    case EXPR_CALL:
        check_generic_call_args(e, gc);
        validate_generic_callee(e, gc);
        break;
    case EXPR_ALLOC:        check_generic_type_operand(e, e->alloc_expr.alloc_type, gc); break;
    case EXPR_DEFAULT:      check_generic_type_operand(e, e->default_expr.target, gc); break;
    case EXPR_SIZE_OF:       check_generic_type_operand(e, e->size_of_expr.target, gc); break;
    case EXPR_ALIGN_OF:      check_generic_type_operand(e, e->align_of_expr.target, gc); break;
    default: break;
    }
}

/* Whether a field access reads a property computed from an option or result
 * (`.is_some`, `.is_err`) rather than a stored field. */
static bool is_computed_property(const Expr *f) {
    Type *t = f->field.object->type;
    if (t && f->kind == EXPR_DEREF_FIELD && t->kind == TYPE_POINTER) t = t->pointer.pointee;
    return t && (t->kind == TYPE_OPTION || t->kind == TYPE_RESULT);
}

/* Is the checked expression e an lvalue: does it name storage that outlives
 * the expression? Only an lvalue has an address or can be assigned to, and a
 * fixed-array field is viewed as a slice only in one. */
static bool is_lvalue_expr(const Expr *e) {
    switch (e->kind) {
    case EXPR_IDENT:                      /* a binding; an extern constant is a C macro */
        return !e->ident.resolved_sym || e->ident.resolved_sym->kind != DECL_EXTERN;
    case EXPR_FIELD:
        /* An enum variant, `i32.max` and a C macro are values. */
        if (e->field.is_variant_constructor || e->field.is_type_property ||
            e->field.is_extern_const)
            return false;
        if (e->field.resolved_member) return true;       /* a module's binding */
        return !is_computed_property(e) && is_lvalue_expr(e->field.object);
    case EXPR_DEREF_FIELD:                /* the pointee has its own lifetime */
        return !is_computed_property(e);
    case EXPR_UNARY_PREFIX:               /* *p: likewise, the pointee */
        return e->unary_prefix.op == TOK_STAR;
    case EXPR_INDEX: {                    /* s[i], p[i]; a tuple's t[0] is a field of t */
        Type *t = e->index.object->type;
        return !(t && t->kind == TYPE_STRUCT) || is_lvalue_expr(e->index.object);
    }
    case EXPR_GUARD:       return is_lvalue_expr(e->guard.body);  /* unguarded s[i] = v */
    default:               return false;  /* function calls, literals, etc. */
    }
}

/* Does e contain control flow that would leave a defer's scope: return and `?`
 * propagation anywhere (they exit the whole function, even from inside a
 * nested loop), break and continue only outside a loop (inside one they are
 * scoped to it). Nested lambdas have their own scope and are not searched.
 * `in_loop` points to a bool saying whether e sits inside a loop. */
static bool ccf_walk(Expr *e, void *in_loop) {
    bool inside = true;
    switch (e->kind) {
    case EXPR_RETURN:
        return true;
    case EXPR_BREAK:
    case EXPR_CONTINUE:
        if (!*(bool *)in_loop) return true;
        break;
    case EXPR_UNARY_POSTFIX:
        if (e->unary_postfix.op == TOK_QUESTION) return true;
        break;
    case EXPR_FUNC:
        return false;
    case EXPR_LOOP:
        return expr_any_child(e, ccf_walk, &inside);
    case EXPR_FOR:
        if ((e->for_expr.iter && ccf_walk(e->for_expr.iter, in_loop)) ||
            (e->for_expr.range_end && ccf_walk(e->for_expr.range_end, in_loop)))
            return true;
        for (int i = 0; i < e->for_expr.body_count; i++)
            if (ccf_walk(e->for_expr.body[i], &inside)) return true;
        return false;
    default:
        break;
    }
    return expr_any_child(e, ccf_walk, in_loop);
}

static bool expr_contains_control_flow(Expr *e) {
    bool in_loop = false;
    return e && ccf_walk(e, &in_loop);
}


/* Byte width of a scalar eligible for bit_cast, or 0 if the type is not
 * eligible. Eligible types are the fixed-width integers (not the
 * target-defined isize/usize) and the floats: every bit pattern of their width
 * is a valid value, which makes bit_cast total (no runtime failure, no guard).
 * bool is excluded because a byte other than 0 or 1 is not a valid bool, so
 * a bit_cast to bool could fabricate an invalid value. */
static int bit_cast_scalar_bytes(Type *t) {
    if (!t) return 0;
    /* A bit-layout struct is its backing integer, and every bit pattern of
     * that integer is a value of the struct (no field type has invalid
     * patterns). */
    if (type_is_bits_struct(t)) return bit_cast_scalar_bytes(t->struc.bits_repr);
    switch (t->kind) {
    case TYPE_INT8:  case TYPE_UINT8:                     return 1;
    case TYPE_INT16: case TYPE_UINT16:                    return 2;
    case TYPE_INT32: case TYPE_UINT32: case TYPE_FLOAT32: return 4;
    case TYPE_INT64: case TYPE_UINT64: case TYPE_FLOAT64: return 8;
    default: return 0;
    }
}

/* Does the body of a marker contain a governed operation the marker would
   actually toggle? `overflow_axis` points to a bool selecting which axis's
   operations count. The search stops at a lambda (a boundary the marker does
   not reach) and at a nested marker on the same axis (which sets its own
   context); a marker on the other axis is transparent. Drives the no-op
   redundancy error. */
static bool governed_effect_walk(Expr *e, void *overflow_axis) {
    bool overflow = *(bool *)overflow_axis;
    switch (e->kind) {
    case EXPR_FUNC:
        if (!e->func.for_body) return false;    /* a loop's body, which it does reach */
        break;
    case EXPR_GUARD:
        if (e->guard.is_overflow_axis == overflow && !e->guard.inherited) return false;
        break;
    case EXPR_ARRAY_LIT:
        /* The size is folded at compile time; only the elements run. */
        for (int i = 0; i < e->array_lit.elem_count; i++)
            if (governed_effect_walk(e->array_lit.elems[i], overflow_axis)) return true;
        return false;
    default:
        if (overflow ? facts_overflow_governs(e, NULL) : facts_guard_governs(e, NULL))
            return true;
        break;
    }
    return expr_any_child(e, governed_effect_walk, overflow_axis);
}

/* Is `e` the captured `let mut` named `name`, or something stored in it? A
 * use of a by-reference capture was rewritten to `*ref` (check_ident). The
 * path goes through the steps readonly_storage_root takes, value fields and
 * inline elements; what a pointer or slice in the variable reaches is not
 * the variable, and a copy of the variable reaches it as well. */
static bool is_by_ref_capture_path(const Expr *e, const char *name) {
    for (;;) {
        switch (e->kind) {
        case EXPR_FIELD:
            if (e->field.resolved_member) return false;
            e = e->field.object;
            continue;
        case EXPR_INDEX: {
            const Expr *o = e->index.object;
            if (!((o->kind == EXPR_FIELD && o->field.fixed_array_type) ||
                  (o->type && (o->type->kind == TYPE_STRUCT ||
                               o->type->kind == TYPE_FIXED_ARRAY))))
                return false;
            e = o;
            continue;
        }
        case EXPR_GUARD: e = e->guard.body; continue;
        case EXPR_UNARY_PREFIX:
            return e->unary_prefix.op == TOK_STAR &&
                   e->unary_prefix.operand->kind == EXPR_IDENT &&
                   e->unary_prefix.operand->ident.is_by_ref_capture &&
                   e->unary_prefix.operand->ident.name == name;
        default: return false;
        }
    }
}

/* Does this closure body change the captured `let mut` `name`: assign it or
 * something stored in it, or take an address that could? */
static bool changes_capture(Expr *e, void *name) {
    if (e->kind == EXPR_ASSIGN && is_by_ref_capture_path(e->assign.target, name))
        return true;
    if (e->kind == EXPR_UNARY_PREFIX && e->unary_prefix.op == TOK_AMP &&
        is_by_ref_capture_path(e->unary_prefix.operand, name))
        return true;
    return expr_any_child(e, changes_capture, name);
}

/* Whether a value of type `t` is a pointer or an option of one, which does not
 * say how many values it points at, so has no copy alloc_copy could make. */
static bool is_pointer_value(Type *t) {
    Type *inner = t->kind == TYPE_OPTION ? t->option.inner : t;
    return inner->kind == TYPE_POINTER || inner->kind == TYPE_ANY_PTR;
}

/* Whether alloc_copy of a value of type `t` stores it into a new heap object
 * (T*?): any value but a slice, string or closure, which keep their type, and
 * the values alloc_copy rejects. */
static bool alloc_copy_boxes(Type *t) {
    return t->kind != TYPE_SLICE && t->kind != TYPE_FUNC &&
           t->kind != TYPE_TYPE_VAR && t->kind != TYPE_VOID &&
           t->kind != TYPE_NEVER && !is_pointer_value(t);
}

/* A heap-promoted closure's context is a copy of the captured values, so a
 * capture that is (or holds) stack data still points into the frame the
 * closure is meant to outlive. This is the judgment that rejects storing stack
 * data in a heap struct field, applied to the implicit store alloc(closure)
 * performs. Reports at the alloc site, naming the capture. */
static bool reject_stack_captures(Expr *alloc_e, Expr *lam) {
    bool bad = false;
    for (int i = 0; i < lam->func.capture_count; i++) {
        Capture *c = &lam->func.captures[i];
        if (c->by_ref) {
            /* A closure that only reads the variable can keep a copy of its
             * current value; one that changes it needs state that outlives
             * the frame, which is a heap object the closure points at. */
            bool changes = false;
            for (int b = 0; b < lam->func.body_count && !changes; b++)
                changes = changes_capture(lam->func.body[b], (void *)c->name);
            if (changes) {
                /* alloc_copy(n) spells the heap slot when it boxes n's value;
                 * a slice, closure or pointer it would copy differently, so
                 * the slot is then alloc(T) and a store. */
                Type *vt = c->type->kind == TYPE_POINTER ? c->type->pointer.pointee : NULL;
                if (vt && alloc_copy_boxes(vt))
                    diag_error(alloc_e->loc,
                        "cannot heap-allocate a closure that changes '%s', a 'let mut' of "
                        "the enclosing function: the closure sees the variable itself, which "
                        "lives in that function's frame; to keep state the closure changes, "
                        "put it on the heap (let %s = alloc_copy(%s)!) and change it through "
                        "the pointer", c->name, c->name, c->name);
                else
                    diag_error(alloc_e->loc,
                        "cannot heap-allocate a closure that changes '%s', a 'let mut' of "
                        "the enclosing function: the closure sees the variable itself, which "
                        "lives in that function's frame; to keep state the closure changes, "
                        "put it in a heap slot (alloc(T), then a store through the pointer) "
                        "and change it through the pointer", c->name);
            } else
                diag_error(alloc_e->loc,
                    "cannot heap-allocate a closure that uses '%s', a 'let mut' of the "
                    "enclosing function: the closure sees the variable itself, which "
                    "lives in that function's frame; to keep its current value, bind it "
                    "with 'let' first (let %s_now = %s) and use that",
                    c->name, c->name, c->name);
            bad = true;
            continue;
        }
        if (!prov_is_stack(c->prov) || !type_has_provenance(c->type)) continue;
        diag_error(alloc_e->loc,
            "cannot heap-allocate a closure capturing stack-allocated %s '%s'; "
            "the context outlives the frame that value lives in",
            type_name(c->type), c->name);
        bad = true;
    }
    return bad;
}

/* Resolve a field access through one pointer level (`p.field` auto-derefs
 * one level). `ptr_type` is the checked pointer type of `e->field.object`.
 * Sets and returns e->type. Const propagates from the pointer; provenance
 * comes from the pointed-to storage. Shared by the EXPR_FIELD auto-deref path
 * and EXPR_DEREF_FIELD nodes. */
static Type *check_pointer_field(CheckCtx *ctx, Expr *e, Type *ptr_type) {
    bool through_const = ptr_type->is_const;
    Type *pointee = resolve_type(ctx, ptr_type->pointer.pointee);
    if (pointee->kind != TYPE_STRUCT) {
        diag_error(e->loc, "field access requires pointer to struct, got pointer to %s",
            type_name(pointee));
        return poison(e);
    }
    Type *ft = resolve_type(ctx, struct_field_type(pointee, e->field.name));
    if (!ft) {
        diag_error(e->loc, "struct '%s' has no field '%s'",
            type_name(pointee), e->field.name);
        return poison(e);
    }
    if (ft->kind == TYPE_FIXED_ARRAY) {
        e->field.fixed_array_type = ft;
        e->type = type_slice(ctx->arena, ft->fixed_array.elem);
        if (through_const) e->type = type_make_const(ctx->arena, e->type);
        inherit_prov(e, e->field.object);
    } else {
        e->type = ft;
        /* Propagate provenance from the pointed-to struct. */
        if (type_has_provenance(ft)) {
            inherit_prov(e, e->field.object);
            e->prov = prov_through(e->prov);
        }
    }
    return e->type;
}

/* If `e` reads an extern function as a value (rather than calling it), return
 * that function's Symbol; otherwise NULL. Requiring a function type excludes
 * extern constants, which are legitimate values. Covers both a bare imported
 * name (EXPR_IDENT.resolved_sym) and qualified module access
 * (EXPR_FIELD.resolved_member). */
static Symbol *extern_fn_value_symbol(Expr *e, Type *t) {
    if (!t || t->kind != TYPE_FUNC) return NULL;
    Symbol *s = expr_symbol(e);
    return (s && s->kind == DECL_EXTERN) ? s : NULL;
}

/* Best-effort source spelling of a name-bearing expr for a diagnostic:
 * "abs" for a bare ident, "c.abs" and "a.b.abs" for module-qualified access.
 * Any other object chain collapses to the field name (the error location
 * disambiguates).
 * Arena-backed because FC identifiers are unbounded. */
static const char *value_ref_display(Arena *a, Expr *e) {
    if (e->kind == EXPR_IDENT)
        return e->ident.name;
    if ((e->kind == EXPR_FIELD || e->kind == EXPR_DEREF_FIELD) &&
        e->field.object && e->field.object->kind == EXPR_IDENT)
        return arena_sprintf(a, "%s.%s", e->field.object->ident.name, e->field.name);
    if (e->kind == EXPR_FIELD && e->field.object && expr_module(e->field.object))
        return arena_sprintf(a, "%s.%s", value_ref_display(a, e->field.object), e->field.name);
    if (e->kind == EXPR_FIELD || e->kind == EXPR_DEREF_FIELD)
        return e->field.name;
    return "?";
}

/* Judge a format spec's modifiers against its conversion and operand type.
 *
 * Every modifier a spec carries must be honored. A modifier fails that in two
 * ways: C11 leaves the flag undefined for that conversion (`%+u`, `%#s`,
 * `%.3c`), or another modifier nullifies it (`%-08d`, `%+ d`, `%0.5d`, a flag
 * written twice). Either way the output silently differs from what the spec
 * says, so it is an error here; the emitted C copies the spec through verbatim
 * and would also fail `-Wall` on every case listed here.
 *
 * The one operand-dependent case is `%d`/`%i`: they emit as `%u` when the
 * operand's type is unsigned (see interp_conv_is_unsigned in facts.c), so they
 * carry no sign for `+` or space to write. */
static void check_interp_spec_mods(InterpSegment *seg, Type *t) {
    InterpSpec s;
    interp_seg_spec(seg, &s);
    SrcLoc loc = seg->expr->loc;
    char conv = seg->conversion;

    /* %T is replaced by the compile-time type name and never reaches the
     * formatter, so no modifier on it can do anything at all. */
    if (conv == 'T') {
        if (s.minus || s.plus || s.space || s.hash || s.zero ||
            s.width > 0 || s.precision >= 0)
            diag_error(loc,
                "%%T takes no flags, width or precision: it is replaced by the "
                "compile-time type name, which never reaches the formatter");
        return;
    }

    bool is_float = (conv == 'f' || conv == 'e' || conv == 'E' ||
                     conv == 'g' || conv == 'G');
    bool is_int   = (conv == 'd' || conv == 'i' || conv == 'u' ||
                     conv == 'x' || conv == 'X' || conv == 'o');
    /* Signed conversion, not signed operand: %u/%x/%X/%o print a bit pattern,
     * and %d/%i of an unsigned operand emit as %u. */
    bool signed_conv = is_float ||
        ((conv == 'd' || conv == 'i') && !(t && type_is_unsigned(t)));

    if (s.repeated)
        diag_error(loc, "format flag '%c' is written twice in %%%.*s",
            s.repeated, seg->text_length, seg->text);

    if ((s.plus || s.space) && !signed_conv) {
        char fl = s.plus ? '+' : ' ';
        if (conv == 'd' || conv == 'i')
            diag_error(loc,
                "format flag '%c' writes the sign of a signed conversion, but "
                "%%%c of an unsigned operand (%s) never writes one",
                fl, conv, type_name(t));
        else
            diag_error(loc,
                "format flag '%c' applies only to signed conversions "
                "(%%d, %%i and the float formats), not %%%c", fl, conv);
    }
    if (s.plus && s.space)
        diag_error(loc,
            "format flags '+' and ' ' conflict: '+' already writes a sign where "
            "' ' would leave a blank");

    if (s.hash && !(is_float || conv == 'x' || conv == 'X' || conv == 'o'))
        diag_error(loc,
            "format flag '#' applies only to %%x, %%X, %%o and the float "
            "formats, not %%%c", conv);

    if (s.zero && !(is_int || is_float))
        diag_error(loc,
            "format flag '0' pads a number, so it applies only to the integer "
            "and float formats, not %%%c", conv);
    else if (s.zero && s.minus)
        diag_error(loc,
            "format flags '0' and '-' conflict: '-' left-justifies the field, "
            "leaving nothing to pad with zeros");
    else if (s.zero && is_int && s.precision >= 0)
        diag_error(loc,
            "format flag '0' is ignored when %%%c carries a precision; the "
            "precision already sets the minimum digits", conv);

    if (s.precision >= 0 && !(is_int || is_float || conv == 's'))
        diag_error(loc,
            "a precision applies only to the integer, float and %%s formats, "
            "not %%%c", conv);
}

/* The generic function a checked expression names, or NULL. */
static Symbol *generic_fn_named(const Expr *e) {
    Symbol *s = e->kind == EXPR_IDENT ? e->ident.resolved_sym
              : e->kind == EXPR_FIELD ? e->field.resolved_member : NULL;
    return s && s->is_generic && s->kind == DECL_LET && e->type && e->type->kind == TYPE_FUNC
         ? s : NULL;
}

/* What to write for generic function `sym`, spelled `name`, as a value: its
 * type arguments, i32 or a size standing for each (malloc'd). */
static char *fn_inst_example(const Symbol *sym, const char *name) {
    char *s = str_sprintf("%s<", name);
    for (int i = 0; i < sym->type_param_count; i++)
        s = str_appendf(s, "%s%s", i ? ", " : "",
            sym->param_kinds && sym->param_kinds[i] == GP_CONST ? "8" : "i32");
    return str_appendf(s, ">");
}

static Type *type_despite_unknown(CheckCtx *ctx, Expr *e);

/* Whether `e` names a sequence function. */
static bool names_seq_fn(Expr *e) {
    const Symbol *sym = e->kind == EXPR_FN_INST ? e->fn_inst.sym : expr_symbol(e);
    const Expr *fn = e->kind == EXPR_IDENT || e->kind == EXPR_FIELD || e->kind == EXPR_FN_INST
                   ? named_fn(e, sym) : NULL;
    return fn && fn->func.is_seq;
}

/* Wrapper around the per-kind type checker. Consumes the one-shot
 * `in_callee_position` / `in_reflection_position` flags and rejects a generic
 * or extern function used as a value (anywhere other than directly in call
 * position or a `%T` reflection slot). */
static Type *check_expr(CheckCtx *ctx, Expr *e) {
    diag_stack_check(e->loc);
    if (e->checked) {
        ctx->in_callee_position = ctx->in_reflection_position = ctx->seq_direct = false;
        return e->type;
    }
    /* Callee and reflection positions are not value positions, so the two
     * function-value checks below are skipped there. */
    bool in_value_position = !(ctx->in_callee_position || ctx->in_reflection_position);
    ctx->in_callee_position = false;
    ctx->in_reflection_position = false;
    /* Track conditional context for static_assert placement (see the
     * CheckCtx field). */
    bool saved_cond_ctx = ctx->in_conditional;
    switch (e->kind) {
    case EXPR_IF: case EXPR_MATCH: case EXPR_LOOP: case EXPR_FOR:
    case EXPR_DEFER:
        ctx->in_conditional = true;
        break;
    case EXPR_FUNC:
        /* A lambda body (other than a declaration's own top-level init)
         * runs later, not where it stands. */
        if (!ctx->is_top_level_init) ctx->in_conditional = true;
        break;
    default:
        break;
    }
    bool saved_vp = ctx->in_value_position;
    ctx->in_value_position = in_value_position;
    Type *t = check_expr_inner(ctx, e);
    ctx->in_value_position = saved_vp;
    ctx->in_conditional = saved_cond_ctx;
    if (ctx->inferring) {
        /* A function whose return type is unknown can be called, but as a value
           its type would spread into others. */
        if (in_value_position && t->kind == TYPE_FUNC && type_is_unknown(t)) t = poison(e);
        if (type_is_error(t)) {
            Type *known = type_despite_unknown(ctx, e);
            if (known) t = e->type = known;
        }
    }
    /* Reject a generic function declaration used as a value: it has no single
     * concrete type until instantiated, so the fix is a wrapper lambda that
     * instantiates it. The test is the resolved symbol's is_generic flag plus
     * a function type, not merely a type that mentions type variables: a
     * function-typed parameter like `f: ('a) -> 'b` carries the enclosing
     * generic's type vars and is concrete in each instance. */
    Symbol *named = in_value_position ? generic_fn_named(e) : NULL;
    if (named) {
        char *eg = fn_inst_example(named, value_ref_display(ctx->arena, e));
        diag_error(e->loc, "generic function '%s' as a value needs its types written, e.g. %s",
            value_ref_display(ctx->arena, e), eg);
        free(eg);
        return poison(e);
    }
    if (in_value_position && t->kind == TYPE_FUNC && !ctx->inferring &&
        seq_elem(t->func.return_type) && names_seq_fn(e)) {
        diag_error(e->loc, "a sequence function is not a value: call it, which makes a sequence "
            "and runs nothing yet");
        return poison(e);
    }
    /* An extern function is a value like any function: codegen reaches it
     * through a wrapper that takes the context argument. A variadic one has
     * no single function type to be a value of. */
    Symbol *ext = in_value_position ? extern_fn_value_symbol(e, t) : NULL;
    if (ext && ext->type->func.is_variadic) {
        const char *nm = value_ref_display(ctx->arena, e);
        diag_error(e->loc,
            "variadic extern function '%s' cannot be used as a value; call it "
            "directly, e.g. %s(...), or wrap a call in a lambda", nm, nm);
        return poison(e);
    }
    return t;
}

/* Judge `u.<name>` as no-payload variant construction: the variant must exist
 * and must be payload-less. These are the non-call counterparts of the checks
 * on `u.<name>(payload)`; without them `u.zzz` would emit an undeclared tag
 * enumerator, and `u.a` naming a payload variant would build it with a
 * zero-filled payload. Returns true when it reported (the caller poisons). */
static bool reject_bad_no_payload_variant(CheckCtx *ctx, Type *ut, Expr *e) {
    const UnionVariant *found = type_union_variant(ut, e->field.name);
    if (!found) {
        diag_error(e->loc, "union '%s' has no variant '%s'",
                   type_name(ut), e->field.name);
        return true;
    }
    /* In callee position this node is the `u.a` of `u.a(5)`, and the call
     * path checks the payload, so say nothing here. */
    if (found->payload && ctx->in_value_position) {
        diag_error(e->loc,
            "variant '%s' requires a payload: write %s.%s(value)",
            e->field.name, type_name(ut), e->field.name);
        return true;
    }
    return false;
}

/* `U.name` where U names the union `usym` (type `ut`): construction of a
 * no-payload variant, or in callee position the constructor a call applies.
 * Every spelling of a union type goes through here: the bare name, a module
 * path (m.u.name) and a companion module's name. A generic union needs its
 * type arguments written. */
static Type *check_union_variant_ref(CheckCtx *ctx, Expr *e, Symbol *usym, Type *ut) {
    if (reject_bad_no_payload_variant(ctx, ut, e))
        return poison(e);
    e->field.is_variant_constructor = true;
    if (usym && usym->is_generic) {
        if (e->field.type_arg_count == 0) {
            diag_error(e->loc,
                "generic union '%s' requires explicit type arguments: %s<...>.%s",
                usym->name, usym->name, e->field.name);
            return poison(e);
        }
        e->type = instantiate_written(ctx, usym, usym->name, e->field.type_args,
                                      e->field.type_arg_count, e->loc);
        return type_is_error(e->type) ? poison(e) : e->type;
    }
    e->type = ut;
    return e->type;
}

/* Whether `name` is a member `E.name` of the enum `et` can name: a variant, or
 * the variant-count property `count`. */
static bool enum_has_member(Type *et, const char *name) {
    return type_enum_variant(et, name) || type_enum_count_is(et, name);
}

/* `E.name` where E names the enum type `et`: a variant, or the variant-count
 * property `count` (an i32 constant; no variant may be named `count`).
 * Like check_union_variant_ref, shared by every spelling of the type. */
static Type *check_enum_member(CheckCtx *ctx, Expr *e, Type *et) {
    if (e->field.type_arg_count > 0) {
        diag_error(e->loc, "enum types take no type arguments");
        return poison(e);
    }
    if (type_enum_variant(et, e->field.name)) {
        e->field.is_variant_constructor = true;
        e->type = et;
        return e->type;
    }
    if (type_enum_count_is(et, e->field.name)) {
        e->field.codegen_name = arena_sprintf(ctx->arena, "%d", et->enu.variant_count);
        e->field.is_type_property = true;
        e->type = type_int32();
        return e->type;
    }
    diag_error(e->loc, "enum '%s' has no variant '%s'", type_name(et), e->field.name);
    return poison(e);
}

static bool check_arg_names(Expr *e, Expr *fn);

/* A union variant constructor `u.variant(payload)`, possibly of a generic
 * union, whose type arguments come from the payload. */
static Type *check_variant_call(CheckCtx *ctx, Expr *e, Type *ft) {
    Type *union_type = ft;
    const char *variant_name = e->call.func->field.name;

    /* The union symbol, for generic instantiation: the object is `u` or
     * `m.u` / `m.sub.u`, already resolved when the callee was checked. */
    Symbol *union_sym = expr_symbol(e->call.func->field.object);
    if (union_sym && union_sym->kind != DECL_UNION) union_sym = NULL;

    /* Instantiate generic union if type args are present */
    int ta_count = e->call.func->field.type_arg_count;
    if (ta_count == 0) ta_count = e->call.type_arg_count;
    Type **ta_types = e->call.func->field.type_args;
    if (!ta_types) ta_types = e->call.type_args;

    if (union_sym && union_sym->is_generic && ta_count > 0) {
        union_type = instantiate_written(ctx, union_sym, union_sym->name, ta_types,
                                         ta_count, e->loc);
        if (type_is_error(union_type)) return poison(e);
    }

    const UnionVariant *variant = type_union_variant(union_type, variant_name);
    if (!variant) {
        diag_error(e->loc, "union '%s' has no variant '%s'",
            type_name(union_type), variant_name);
        return poison(e);
    }
    Type *payload_type = resolve_type(ctx, variant->payload);
    if (!payload_type) {
        diag_error(e->loc, "variant '%s' takes no payload", variant_name);
        return poison(e);
    }
    if (e->call.arg_count != 1) {
        diag_error(e->loc, "variant constructor takes exactly 1 argument");
        return poison(e);
    }
    if (!check_arg_names(e, NULL)) return poison(e);
    Type *arg_type = check_expr(ctx, e->call.args[0]);
    if (type_is_error(arg_type)) { return poison(e); }

    if (!type_eq(arg_type, payload_type) && !type_contains_type_var(payload_type)) {
        if (type_can_widen(arg_type, payload_type)) {
            e->call.args[0] = wrap_widen(ctx, e->call.args[0], payload_type);
        } else {
            diag_error(e->call.args[0]->loc,
                "variant '%s': expected %s, got %s",
                variant_name, type_name(payload_type), type_name(arg_type));
            return poison(e);
        }
    }
    e->type = union_type;
    /* Propagate stack provenance so a variant carrying a stack
       pointer taints the union value. */
    if (prov_is_followed(e->call.args[0]->prov) &&
        type_has_provenance(e->call.args[0]->type))
        e->prov = e->call.args[0]->prov;
    e->elem_prov = e->call.args[0]->elem_prov;
    return e->type;
}

static const Expr *static_fn_of(CheckCtx *ctx, Expr *e);

/* The function a callee names: the lambda of the `let` that declares it (`sym`
 * is the callee's symbol), or NULL for a function value or an extern. A call
 * may leave out the arguments whose parameters have defaults there. */
static Expr *named_fn(Expr *callee, const Symbol *sym) {
    if (callee->kind == EXPR_IDENT && callee->ident.is_local) return callee->ident.local_fn;
    return sym && sym->decl && decl_is_function(sym->decl) ? sym->decl->let.init : NULL;
}

/* How many parameters the source gives `fn`. */
static int written_params(const Expr *fn) {
    return fn->func.param_count - (fn->func.is_seq && fn->func.seq_type);
}

/* How many arguments a call that names `fn` must write. */
static int required_params(const Expr *fn) {
    int n = written_params(fn);
    while (n > 0 && fn->func.params[n - 1].default_value) n--;
    return n;
}

/* The function `e`, a function value, is known to be, if that function has
 * defaults: a value of it takes every argument. */
static Expr *defaults_dropped_by(CheckCtx *ctx, Expr *e) {
    const Expr *t = static_fn_of(ctx, e);
    if (!t) return NULL;
    Expr *fn = t->kind == EXPR_FUNC ? (Expr *)t : named_fn((Expr *)t, expr_symbol((Expr *)t));
    return fn && required_params(fn) < written_params(fn) ? fn : NULL;
}

/* Whether the call `e`, of the function `fn` (named_fn; NULL when it names
 * none), names its arguments properly: after those passed by position, each
 * with a parameter that has a default and gets one argument. Fills in the
 * parameter each name stands for. */
static bool check_arg_names(Expr *e, Expr *fn) {
    ArgName *names = e->call.arg_names;
    if (!names) return true;
    bool ok = true;
    int positional = 0;
    while (!names[positional].name) positional++;
    if (!fn) {
        diag_error(names[positional].loc, "argument '%s' cannot be named: only a call of a "
            "'let' function by its own name can name arguments", names[positional].name);
        return false;
    }
    for (int i = positional; i < e->call.arg_count; i++) {
        ArgName *an = &names[i];
        if (!an->name) {
            diag_error(e->call.args[i]->loc, "argument %d is passed by position after a named "
                "one; the arguments passed by position come first", i + 1);
            ok = false;
            continue;
        }
        if (strcmp(an->name, "_") == 0) {
            diag_error(an->loc, "'_' names no parameter: pass this argument by position");
            ok = false;
            continue;
        }
        int at = 0;
        while (at < written_params(fn) && fn->func.params[at].name != an->name) at++;
        if (at == written_params(fn)) {
            diag_error(an->loc, "the function has no parameter '%s' to name ('=' in an "
                "argument names a parameter)", an->name);
            ok = false;
            continue;
        }
        const Param *p = &fn->func.params[at];
        bool twice = at < positional;
        for (int k = positional; k < i; k++) twice = twice || names[k].param == p;
        an->param = p;
        if (!p->default_value) {
            diag_error(an->loc, "argument '%s' cannot be named: its parameter has no default, "
                "so it is passed by position", an->name);
            ok = false;
        } else if (twice) {
            diag_error(an->loc, "argument '%s' is given twice%s", an->name,
                at < positional ? ": it is already passed by position" : "");
            ok = false;
        }
    }
    if (ok && positional < required_params(fn)) {
        int least = required_params(fn);
        diag_error(e->loc, "expected at least %d argument%s before the named ones, got %d",
            least, least == 1 ? "" : "s", positional);
        ok = false;
    }
    return ok;
}

/* The index of the parameter that argument i of `e`, still in written order,
 * is for (after check_arg_names). */
static int arg_param_index(const Expr *e, const Expr *fn, int i) {
    const ArgName *names = e->call.arg_names;
    return names && names[i].name ? (int)(names[i].param - fn->func.params) : i;
}

/* Judge the number of arguments the call `e` writes against `ft`, given the
 * function it names (named_fn). */
static bool check_arg_count(CheckCtx *ctx, Expr *e, Type *ft, Expr *fn) {
    int most = ft->func.param_count, least = fn ? required_params(fn) : most;
    int got = e->call.arg_count;
    if (got >= least && got <= most) return true;
    if (least < most) {
        diag_error(e->loc, "expected %d to %d arguments, got %d", least, most, got);
    } else if (!fn && got < most && defaults_dropped_by(ctx, e->call.func)) {
        diag_error(e->loc, "expected %d arguments, got %d: this calls a function value, "
            "whose type has no defaults; call the function by its own name to leave "
            "arguments out", most, got);
    } else {
        diag_error(e->loc, "expected %d arguments, got %d", most, got);
    }
    return false;
}

/* For a function, or a pointer to one, used where C's `any*` is wanted, or a C
 * function pointer where an FC function is: how to say it (malloc'd), else
 * NULL. */
static char *c_pointer_hint(Type *from, Type *want) {
    if (from && type_c_func_of(want, from))
        return str_dup("; a lambda that calls it makes an FC function of it");
    if (!from || !want) return NULL;
    /* The one that would drop its elements' const: say which type takes both. */
    if (want->kind == from->kind && (want->kind == TYPE_SLICE || want->kind == TYPE_POINTER)) {
        Type *fe = from->kind == TYPE_SLICE ? from->slice.elem : from->pointer.pointee;
        Type *we = want->kind == TYPE_SLICE ? want->slice.elem : want->pointer.pointee;
        if (want->is_const && type_is_const(fe) && !type_is_const(we) &&
            type_eq_ignore_const(fe, we)) {
            const char *en = type_name(fe);
            return str_sprintf("; its elements are read-only, and '%s' would hand them out as "
                "writable: 'const (%s)%s' takes both", type_name(want), en,
                want->kind == TYPE_SLICE ? "[]" : "*");
        }
    }
    if (want->kind != TYPE_ANY_PTR) return NULL;
    Type *fn = from->kind == TYPE_POINTER ? from->pointer.pointee : from;
    if (fn->kind != TYPE_FUNC && fn->kind != TYPE_C_FUNC) return NULL;
    return str_sprintf("; to give C the function, declare the C side as a C function "
                       "pointer, %s%s, and pass the function itself",
                       fn->kind == TYPE_FUNC ? "extern " : "", type_name(fn));
}

/* For argument `arg`, which does not fit the function type `want`: when it
 * names a function whose defaults would make it fit, how to say so (malloc'd),
 * else NULL. */
static char *defaults_hint(CheckCtx *ctx, Expr *arg, Type *want) {
    char *c_hint = c_pointer_hint(arg->type, want);
    if (c_hint) return c_hint;
    if (want->kind != TYPE_FUNC || arg->kind == EXPR_FUNC || !arg->type || arg->type->kind != TYPE_FUNC) return NULL;
    Expr *fn = defaults_dropped_by(ctx, arg);
    int n = want->func.param_count;
    if (!fn || n < required_params(fn) || n >= fn->func.param_count) return NULL;
    char *params = str_sprintf(""), *args = str_sprintf("");
    for (int i = 0; i < n; i++) {
        Param *p = &fn->func.params[i];
        params = str_appendf(params, "%s%s: %s", i ? ", " : "", p->name, type_name(p->type));
        args = str_appendf(args, "%s%s", i ? ", " : "", p->name);
    }
    char *hint = str_sprintf("; a function passed as a value takes all its arguments, so "
        "its defaults need a lambda: (%s) -> %s(%s)", params,
        value_ref_display(ctx->arena, arg), args);
    free(params);
    free(args);
    return hint;
}

/* A default that names a type variable is judged by the types the call gives
 * it, as the function's body is. */
static bool check_default_instance(CheckCtx *ctx, Expr *e, Expr *def, Symbol *sym,
                                   Type **bindings) {
    GenGraph *g = ctx->gen_graph;
    int ntp = sym->type_param_count;
    int node = gen_node(g, sym, arena_dup(ctx->arena, bindings, ntp, sizeof(Type *)),
                        sym->type);
    InstFrame *frame = arena_alloc(ctx->arena, sizeof *frame);   /* a cut node may keep it */
    *frame = (InstFrame){ e->loc, NULL, g, node };
    GenRun run = { .g = g, .stamp = ++g->runs, .ok = true };
    GenericCheck gc = { ctx->arena, sym->type_params, bindings, ntp, frame, true, &run,
                        0, node, false };
    validate_generic_expr(def, &gc);
    return gen_finish(&run, ctx->arena) && gc.ok;
}

/* Put the arguments of the call `e` in the order of the parameters of the
 * function it names, with a copy of the default of each one it leaves out. For
 * a generic function `sym`, `bindings` are the call's type arguments. The
 * caller has checked the names and the count. */
static bool complete_args(CheckCtx *ctx, Expr *e, Expr *fn, Symbol *sym, Type **bindings) {
    int written = e->call.arg_count;
    if (!fn || (written == written_params(fn) && !e->call.arg_names)) return true;
    if (ctx->inferring) return true;    /* the defaults say nothing of the result */
    ArgCopy as = { .loc = e->loc, .loop_level = ctx->scope->loop_level };
    if (sym) {
        as.vars = sym->type_params;
        as.bindings = bindings;
        as.count = sym->type_param_count;
    }
    int count = written_params(fn);
    Expr **args = arena_alloc(ctx->arena, sizeof(Expr *) * (size_t)count);
    memset(args, 0, sizeof(Expr *) * (size_t)count);
    ArgName *names = NULL;
    if (e->call.arg_names) {
        names = arena_alloc(ctx->arena, sizeof(ArgName) * (size_t)count);
        memset(names, 0, sizeof(ArgName) * (size_t)count);
    }
    int *order = arena_alloc(ctx->arena, sizeof(int) * (size_t)count);
    int turns = 0;
    for (int i = 0; i < written; i++) {
        int at = arg_param_index(e, fn, i);
        args[at] = e->call.args[i];
        if (names) names[at] = e->call.arg_names[i];
        order[turns++] = at;
    }
    for (int i = 0; i < count; i++) {
        if (args[i]) continue;
        Param *p = &fn->func.params[i];
        if (p->default_bad) return false;
        if (!p->default_arg) {
            /* Its declaration is still being checked: the default itself leads
             * here, through a function it names. */
            diag_error(e->loc, "circular dependency: the default of parameter '%s' depends "
                "on this call, which leaves the argument out; pass it here", p->name);
            return false;
        }
        if (sym && !bindings_contain_type_vars(bindings, as.count) &&
            !check_default_instance(ctx, e, p->default_arg, sym, bindings))
            return false;
        args[i] = const_clone_expr(ctx, p->default_arg, &as);
        order[turns++] = i;
    }
    bool reordered = false;
    for (int k = 0; k < count; k++) reordered = reordered || order[k] != k;
    e->call.eval_order = reordered ? order : NULL;
    e->call.arg_names = names;
    e->call.args = args;
    e->call.arg_count = count;
    e->call.default_count = count - written;
    return true;
}

static Type *with_bindings_so_far(CheckCtx *ctx, Type *t, const char **names,
                                  Type **bindings, int count);

/* Where a generic call's parameters or a generic struct's fields give types to
 * values, the ones typed 'a alone are matched after the rest. A variable that
 * another one's type fixes (the array_list<'a>* of add) is `anchored`, and a
 * value for it widens as to a written type; this does so to *slot, whose slot
 * type is `t`, and returns true. A variable that only slots typed 'a mention
 * has no anchor, and their values must agree exactly. Which it is depends on
 * the declaration, never on the order the values are written in. */
static bool widen_to_anchor(CheckCtx *ctx, Expr **slot, const Type *t, const char **names,
                            Type **bindings, const bool *anchored, int count) {
    Type *from = (*slot)->type;
    for (int k = 0; k < count; k++) {
        if (!anchored[k] || names[k] != t->type_var.name) continue;
        if (type_eq(from, bindings[k]) || !type_can_widen(from, bindings[k])) return false;
        *slot = wrap_widen(ctx, *slot, bindings[k]);
        return true;
    }
    return false;
}

/* The type variable at the end of `t` when what leads to it could widen by
 * gaining `const` there: `const 'a[]`, `const (const 'a*)[]`, `'a?`, `'a!`, but
 * not `'a[]` or `list<'a>*`, which hold 'a exactly. The path is the one a
 * concrete type widens along (type_widen_repr_preserving). */
static const Type *const_open_var(const Type *t) {
    while (t->kind == TYPE_OPTION || t->kind == TYPE_RESULT)
        t = t->kind == TYPE_OPTION ? t->option.inner : t->result.inner;
    if (t->kind == TYPE_TYPE_VAR) return t;
    for (;;) {
        if (t->kind == TYPE_OPTION) t = t->option.inner;
        else if (t->kind == TYPE_POINTER && t->is_const) t = t->pointer.pointee;
        else if (t->kind == TYPE_SLICE && t->is_const) t = t->slice.elem;
        else return t->kind == TYPE_TYPE_VAR ? t : NULL;
    }
}

/* The order a generic call's parameters or a generic struct's fields are
 * matched in: those that hold their variables exactly, those that fix one only
 * up to `const` (bind_const_open), functions, which may widen to what the
 * others fix (unify_function), and those typed 'a alone. */
enum { MATCH_EXACT, MATCH_CONST_OPEN, MATCH_FUNCTION, MATCH_BARE, MATCH_COUNT };

static int match_turn(const Type *t) {
    return t->kind == TYPE_TYPE_VAR ? MATCH_BARE
         : t->kind == TYPE_FUNC     ? MATCH_FUNCTION
         : const_open_var(t)        ? MATCH_CONST_OPEN
                                    : MATCH_EXACT;
}

/* One value to match: the expression in *slot, for a slot of type `type`,
 * which is NULL for a value already rejected. */
typedef struct { Expr **slot; Type *type; } MatchItem;

/* What a const-open item gives its variable by itself, or NULL. */
static Type *const_open_binding(CheckCtx *ctx, const MatchItem *m, const char **name) {
    Type *b = NULL;
    *name = const_open_var(m->type)->type_var.name;
    return unify(ctx->arena, m->type, (*m->slot)->type, name, &b, 1) ? b : NULL;
}

/* Whether every const-open item that fixes `name` takes `to` for it. */
static bool const_open_items_take(CheckCtx *ctx, const MatchItem *items, int n,
                                  const char *name, Type *to) {
    for (int i = 0; i < n; i++) {
        if (!items[i].type || match_turn(items[i].type) != MATCH_CONST_OPEN) continue;
        const char *var;
        Type *b = const_open_binding(ctx, &items[i], &var);
        if (!b || var != name) continue;
        if (!type_gains_const(b, to) ||
            !type_widen_repr_preserving((*items[i].slot)->type,
                type_substitute(ctx->arena, items[i].type, &name, &to, 1))) return false;
    }
    return true;
}

/* Bind the variables that only const-open items fix. A str[] given for a
 * `const 'a[]` fits 'a = str and 'a = const str alike, so 'a is the one of the
 * types the items give it that all of them widen to. A value for a slot typed
 * 'a alone may be that type too, where it differs by `const` only: "x" beside
 * a str[] makes 'a = const str. All are compared before any is bound, so the
 * order they are written in decides nothing. */
static void bind_const_open(CheckCtx *ctx, const MatchItem *items, int n,
                            const char **names, Type **bindings, int count) {
    for (int k = 0; k < count; k++) {
        if (bindings[k]) continue;
        Type *base = NULL;
        for (int i = 0; i < n && !base; i++) {
            if (!items[i].type || match_turn(items[i].type) != MATCH_CONST_OPEN) continue;
            const char *var;
            Type *b = const_open_binding(ctx, &items[i], &var);
            if (b && var == names[k] && const_open_items_take(ctx, items, n, var, b)) base = b;
        }
        if (!base) continue;    /* none fixes it, or no two agree: matching reports it */
        bindings[k] = base;
        for (int i = 0; i < n; i++) {
            if (!items[i].type || items[i].type->kind != TYPE_TYPE_VAR ||
                items[i].type->type_var.name != names[k]) continue;
            Type *from = (*items[i].slot)->type;
            if (type_gains_const(bindings[k], from) &&
                const_open_items_take(ctx, items, n, names[k], from)) bindings[k] = from;
        }
    }
}

/* Widen the value in *slot to `t` under the bindings so far, when that changes
 * only what it promises: a str[] for a `const 'a[]` where 'a is const str. */
static bool widen_const_open(CheckCtx *ctx, Expr **slot, Type *t, const char **names,
                             Type **bindings, int count) {
    Type *to = with_bindings_so_far(ctx, t, names, bindings, count);
    if (type_eq((*slot)->type, to) || !type_widen_repr_preserving((*slot)->type, to)) return false;
    *slot = wrap_widen(ctx, *slot, to);
    return true;
}

/* Match one part of a function type, a parameter or the result: exactly, or,
 * when what is bound already fixes the slot's side, by a widening that keeps
 * its bits (`inward`: from the slot's type to the value's, as a parameter's
 * goes). */
static bool unify_function_part(CheckCtx *ctx, Type *slot, Type *value, bool inward,
                                const char **names, Type **bindings, int count) {
    Type **trial = arena_dup(ctx->arena, bindings, count, sizeof(Type *));
    if (unify(ctx->arena, slot, value, names, trial, count)) {
        memcpy(bindings, trial, sizeof(Type *) * (size_t)count);
        return true;
    }
    slot = with_bindings_so_far(ctx, slot, names, bindings, count);
    return inward ? type_widen_repr_preserving(slot, value)
                  : type_widen_repr_preserving(value, slot);
}

/* Unify the function type `t` with the function value in *slot, widening the
 * value when only `const` is between them: where xs, a str[], fixes 'a = str,
 * an ('a) -> bool takes a (const str) -> bool. */
static bool unify_function(CheckCtx *ctx, Expr **slot, Type *t, const char **names,
                           Type **bindings, int count) {
    Type *from = (*slot)->type;
    if (from->kind != TYPE_FUNC || from->func.param_count != t->func.param_count) return false;
    Type **trial = arena_dup(ctx->arena, bindings, count, sizeof(Type *));
    for (int i = 0; i < t->func.param_count; i++)
        if (!unify_function_part(ctx, t->func.param_types[i], from->func.param_types[i], true,
                                 names, trial, count)) return false;
    if (!unify_function_part(ctx, t->func.return_type, from->func.return_type, false,
                             names, trial, count)) return false;
    Type *to = with_bindings_so_far(ctx, t, names, trial, count);
    if (!type_eq(from, to)) {
        if (!type_widen_repr_preserving(from, to)) return false;
        *slot = wrap_widen(ctx, *slot, to);
    }
    memcpy(bindings, trial, sizeof(Type *) * (size_t)count);
    return true;
}

/* `t` for a mismatch message, with the variables bound so far substituted:
 * once 'a is i32 the useful message is "expected i32, got bool", not
 * "expected 'a". Variables still unbound stay spelled as themselves. */
static Type *with_bindings_so_far(CheckCtx *ctx, Type *t, const char **names,
                                  Type **bindings, int count) {
    const char **bn = arena_alloc(ctx->arena, sizeof(const char *) * (size_t)(count + 1));
    Type **bt = arena_alloc(ctx->arena, sizeof(Type *) * (size_t)(count + 1));
    int nb = 0;
    for (int k = 0; k < count; k++) {
        if (!bindings[k]) continue;
        bn[nb] = names[k];
        bt[nb++] = bindings[k];
    }
    if (nb == 0) return t;
    /* Substituting only for the message: drop a failure it stashes, but not
       one another site owns. */
    bool pending = const_eval_error_pending();
    Type *s = type_substitute(ctx->arena, t, bn, bt, nb);
    if (!pending) (void)const_eval_take_error(NULL);
    return s && !type_is_error(s) ? s : t;
}

/* Check the instance of generic function `sym` (of type `ft`) at `bindings`,
 * and all it leads to (gen_run), for its use at `loc` in checked code. A use in
 * a generic body, whose bindings hold type variables, is checked with each
 * instance of that body. A template that has errors itself (its last body
 * expression is TYPE_ERROR) is not, to avoid cascading noise at its uses. */
static bool check_fn_instance(CheckCtx *ctx, Symbol *sym, Type **bindings, Type *ft,
                              SrcLoc loc) {
    int ntp = sym->type_param_count;
    if (ctx->inferring || bindings_contain_type_vars(bindings, ntp)) return true;
    Expr *fn = sym->decl && sym->decl->kind == DECL_LET ? sym->decl->let.init : NULL;
    if (!fn || fn->kind != EXPR_FUNC) return true;
    if (fn->func.body_count > 0) {
        Expr *last = fn->func.body[fn->func.body_count - 1];
        if (last->type && type_is_error(last->type)) return true;
    }
    int root = gen_node(ctx->gen_graph, sym,
                        arena_dup(ctx->arena, bindings, ntp, sizeof(Type *)), ft);
    return gen_run(ctx->gen_graph, ctx->arena, root, loc);
}

/* An EXPR_FN_INST for generic function `sym` at `bindings`, of the function
 * type `type`. */
static Expr fn_inst_expr(CheckCtx *ctx, Symbol *sym, Type **bindings, Type *type, SrcLoc loc) {
    int n = sym->type_param_count;
    Expr e = { .kind = EXPR_FN_INST, .loc = loc, .type = type };
    e.fn_inst.sym = sym;
    e.fn_inst.type_arg_count = n;
    e.fn_inst.type_args = arena_dup(ctx->arena, bindings, n, sizeof(Type *));
    if (!ctx->inferring && !bindings_contain_type_vars(bindings, n))
        e.fn_inst.mangled_name = mono_register(ctx->mono_table, ctx->arena, ctx->intern,
            mono_fn_base_name(sym), NULL, bindings, n, sym->decl, DECL_LET, sym->type_params, n);
    return e;
}

/* `name<Types>` as a value, parsed as a call without arguments: `e` becomes the
 * instance of generic function `sym`, of type `ft`, at the types written. With no
 * arguments to decide any, all of them are: those in the function's <> first,
 * then the others as its parameters mention them, the order of type_params. */
static Type *check_fn_inst(CheckCtx *ctx, Expr *e, Symbol *sym, Type *ft) {
    int n = sym->type_param_count;
    Expr *name = e->call.func;
    if (e->call.type_arg_count != n) {
        char *vars = str_dup("");
        for (int i = 0; i < n; i++)
            vars = str_appendf(vars, "%s%s", i ? ", " : "", sym->type_params[i]);
        diag_error(e->loc, "generic function '%s' as a value takes %d type argument%s (%s), got %d",
            value_ref_display(ctx->arena, name), n, n == 1 ? "" : "s", vars,
            e->call.type_arg_count);
        free(vars);
        return poison(e);
    }
    Type **args = resolve_generic_args(ctx, sym->name, sym->type_params, sym->param_kinds,
                                       e->call.type_args, n, e->loc);
    if (!args) return poison(e);
    Type *t = arena_alloc(ctx->arena, sizeof(Type));
    *t = *type_substitute(ctx->arena, ft, sym->type_params, args, n);
    t->func.type_params = NULL;
    t->func.type_param_count = 0;
    if (!type_contains_type_var(t)) t = resolve_generic_types_in_ret(ctx, t);
    *e = fn_inst_expr(ctx, sym, args, t, name->loc);
    e->fn_inst.name = name;
    /* Last, since in a recursive function it walks the body `e` is in. */
    return check_fn_instance(ctx, sym, args, ft, e->loc) ? t : poison(e);
}

/* The return type of generic function type `ft` when the bindings found so far
 * decide it, or NULL: a call whose other arguments are of unknown type still has
 * it. Only for inference. */
static Type *known_return(CheckCtx *ctx, Type *ft, const char **names, Type **bindings,
                          int count) {
    Type *ret = ft->func.return_type;
    if (type_is_unknown(ret)) return NULL;
    const char **vars = NULL, **bound = arena_alloc(ctx->arena, sizeof(char *) * (size_t)count);
    Type **types = arena_alloc(ctx->arena, sizeof(Type *) * (size_t)count);
    int n = 0, cap = 0, k = 0;
    for (int i = 0; i < count; i++)
        if (bindings[i]) {
            bound[k] = names[i];
            types[k++] = bindings[i];
        }
    type_collect_vars(ret, &vars, &n, &cap);
    bool all = true;
    for (int i = 0; i < n; i++) {
        bool found = false;
        for (int j = 0; j < k; j++) found = found || bound[j] == vars[i];
        all = all && found;
    }
    free(vars);
    if (!all) return NULL;
    ret = type_substitute(ctx->arena, ret, bound, types, k);
    return type_contains_type_var(ret) ? ret : resolve_generic_types_in_ret(ctx, ret);
}

/* A call of a generic function: its type arguments, written or inferred
 * from the arguments, the instance checked against its body under them,
 * and the concrete return type. */
static Type *check_generic_call(CheckCtx *ctx, Expr *e, Type *ft, Symbol *callee_sym) {
    if (!callee_sym || !callee_sym->is_generic) {
        diag_error(e->loc, "cannot resolve generic function '%s'",
            e->call.func->kind == EXPR_IDENT ? e->call.func->ident.name : "?");
        return poison(e);
    }

    int ntp = callee_sym->type_param_count;
    Type **bindings = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)ntp);
    memset(bindings, 0, sizeof(Type*) * (size_t)ntp);

    /* Fill from explicit type args if provided */
    if (e->call.type_arg_count > 0) {
        int n_explicit = callee_sym->explicit_type_param_count;
        if (n_explicit == 0) {
            diag_error(e->loc,
                "function '%s' has no explicit type parameters; "
                "type arguments are inferred from call arguments",
                callee_sym->name);
            return poison(e);
        }
        if (e->call.type_arg_count != n_explicit) {
            diag_error(e->loc,
                "expected %d explicit type argument(s), got %d",
                n_explicit, e->call.type_arg_count);
            return poison(e);
        }
        Type **explicit_args = resolve_generic_args(ctx, callee_sym->name,
            callee_sym->type_params, callee_sym->param_kinds, e->call.type_args,
            n_explicit, e->loc);
        if (!explicit_args) return poison(e);
        for (int i = 0; i < n_explicit; i++) bindings[i] = explicit_args[i];
    }

    Expr *fn = named_fn(e->call.func, callee_sym);
    if (!check_arg_names(e, fn) || !check_arg_count(ctx, e, ft, fn)) return poison(e);

    /* Type-check the arguments, in the order they are written */
    bool arg_err = false;
    bool *rejected = arena_alloc(ctx->arena, sizeof(bool) * (size_t)(e->call.arg_count + 1));
    memset(rejected, 0, sizeof(bool) * (size_t)(e->call.arg_count + 1));
    for (int i = 0; i < e->call.arg_count; i++) {
        Type *at = check_operand(ctx, e->call.args[i]);
        if (type_is_error(at)) { arg_err = rejected[i] = true; continue; }
        /* A concrete parameter rejects void by type mismatch, but a
         * type variable would bind to it and produce an instance taking
         * `void x`. Void cannot be passed as an argument. */
        if (at->kind == TYPE_VOID) {
            diag_error(e->call.args[i]->loc,
                "%s is a void expression; void cannot be "
                "passed as an argument", arg_display(e, i));
            arg_err = rejected[i] = true;
        }
        if (at->kind == TYPE_NEVER) {
            diag_error(e->call.args[i]->loc, "%s has no value (type never): "
                "every path through it diverges", arg_display(e, i));
            arg_err = rejected[i] = true;
        }
    }

    /* Match them to the parameters, those typed 'a alone last (see
     * widen_to_anchor). */
    const char **tps = callee_sym->type_params;
    bool *anchored = arena_alloc(ctx->arena, sizeof(bool) * (size_t)(ntp + 1));
    MatchItem *items = arena_alloc(ctx->arena, sizeof(MatchItem) * (size_t)(e->call.arg_count + 1));
    for (int i = 0; i < e->call.arg_count; i++)
        items[i] = (MatchItem){ &e->call.args[i],
            rejected[i] ? NULL : ft->func.param_types[arg_param_index(e, fn, i)] };
    for (int turn = 0; turn < MATCH_COUNT; turn++) {
        if (turn == MATCH_CONST_OPEN)
            bind_const_open(ctx, items, e->call.arg_count, tps, bindings, ntp);
        for (int k = 0; k < ntp; k++) anchored[k] = bindings[k] != NULL;
        for (int i = 0; i < e->call.arg_count; i++) {
            Type *pt = items[i].type;
            if (!pt || match_turn(pt) != turn) continue;
            Type *at = e->call.args[i]->type;
            if (turn == MATCH_BARE &&
                widen_to_anchor(ctx, &e->call.args[i], pt, tps, bindings, anchored, ntp))
                continue;
            if (turn == MATCH_FUNCTION &&
                unify_function(ctx, &e->call.args[i], pt, tps, bindings, ntp))
                continue;
            if (unify(ctx->arena, pt, at, tps, bindings, ntp)) continue;
            if (turn == MATCH_CONST_OPEN &&
                widen_const_open(ctx, &e->call.args[i], pt, tps, bindings, ntp))
                continue;
            /* Unify failed: try implicit widening for a concrete param */
            if (!type_contains_type_var(pt) && type_can_widen(at, pt)) {
                e->call.args[i] = wrap_widen(ctx, e->call.args[i], pt);
                continue;
            }
            Type *shown = with_bindings_so_far(ctx, pt, tps, bindings, ntp);
            char *hint = defaults_hint(ctx, e->call.args[i], shown);
            diag_error(e->call.args[i]->loc,
                "%s: expected %s, got %s%s", arg_display(e, i),
                type_name(shown), type_name(at), hint ? hint : "");
            free(hint);
            arg_err = true;
        }
    }
    if (arg_err) {
        Type *known = ctx->inferring ? known_return(ctx, ft, tps, bindings, ntp) : NULL;
        if (known) return e->type = known;
        return poison(e);
    }

    /* Check all type vars resolved */
    for (int i = 0; i < ntp; i++) {
        if (!bindings[i]) {
            bool is_const = callee_sym->param_kinds &&
                            callee_sym->param_kinds[i] == GP_CONST;
            diag_error(e->loc, "could not infer %s %s",
                is_const ? "const parameter" : "type variable",
                callee_sym->type_params[i]);
            return poison(e);
        }
    }

    if (!complete_args(ctx, e, fn, callee_sym, bindings)) return poison(e);

    if (!check_fn_instance(ctx, callee_sym, bindings, ft, e->loc)) return poison(e);

    /* Substitute to get concrete return type */
    Type *concrete_ret = type_substitute(ctx->arena, ft->func.return_type,
        callee_sym->type_params, bindings, ntp);

    /* Register mono instances for any generic struct/union in the return type */
    if (concrete_ret && !type_contains_type_var(concrete_ret)) {
        concrete_ret = resolve_generic_types_in_ret(ctx, concrete_ret);
    }

    /* Store the inferred type args on the call for codegen */
    e->call.type_args = arena_dup(ctx->arena, bindings, ntp, sizeof(Type*));
    e->call.type_arg_count = ntp;

    /* A binding that still has type vars is a call inside a generic body;
     * mono_discover_transitive registers it per instance */
    if (!ctx->inferring && !bindings_contain_type_vars(bindings, ntp)) {
        const char *mangled = mono_register(ctx->mono_table, ctx->arena, ctx->intern,
            mono_fn_base_name(callee_sym), NULL, bindings, ntp, callee_sym->decl,
            DECL_LET, callee_sym->type_params, ntp);
        e->call.mangled_name = mangled;
    }

    e->call.is_indirect = false;
    e->type = concrete_ret;
    return e->type;
}

/* The static function a checked function value names (fn_static_target),
 * or NULL. A local name is resolved through its binding here
 * (Expr.ident.static_fn), which is how an alias of an alias reaches the
 * function. */
static const Expr *static_fn_of(CheckCtx *ctx, Expr *e) {
    if (e->kind == EXPR_IDENT && e->ident.is_local && !e->ident.static_fn)
        e->ident.static_fn = scope_lookup_static_fn(ctx->scope, e->ident.name);
    return fn_static_target(e);
}

/* A call of the built-in hash or compare: `e` becomes an EXPR_HASH, or an
 * EXPR_BINARY of TOK_COMPARE, whose operands are those of a comparison. */
static Type *check_builtin_fn_call(CheckCtx *ctx, Expr *e) {
    bool hash = e->call.func->ident.builtin_fn == BUILTIN_FN_HASH;
    const char *name = hash ? "hash" : "compare", *form = hash ? "hash(x)" : "compare(a, b)";
    if (e->call.type_arg_count > 0) {
        diag_error(e->loc, "%s takes no type arguments; write %s", name, form);
        return poison(e);
    }
    bool named = false;
    for (int i = 0; e->call.arg_names && i < e->call.arg_count; i++)
        named = named || e->call.arg_names[i].name;
    if (e->call.arg_count != (hash ? 1 : 2) || named) {
        diag_error(e->loc, "%s takes %s, as in %s", name, hash ? "one value" : "two values", form);
        return poison(e);
    }
    Expr **args = e->call.args;
    SrcLoc loc = e->call.func->loc;
    if (!hash) {
        memset(&e->call, 0, sizeof e->call);
        e->kind = EXPR_BINARY;
        e->loc = loc;
        e->binary.op = TOK_COMPARE;
        e->binary.left = args[0];
        e->binary.right = args[1];
        return check_expr(ctx, e);
    }
    Type *t = check_operand(ctx, args[0]);
    if (type_is_error(t)) return poison(e);
    if (t->kind == TYPE_VOID || t->kind == TYPE_NEVER) {
        diag_error(args[0]->loc, "hash: the argument has no value (type %s)", type_name(t));
        return poison(e);
    }
    memset(&e->call, 0, sizeof e->call);
    e->kind = EXPR_HASH;
    e->loc = loc;
    e->hash_expr.operand = args[0];
    e->type = type_int64();
    return e->type;
}

static Type *check_plain_call(CheckCtx *ctx, Expr *e) {
    /* If this call was already type-checked (e.g. during on-demand checking
     * of a forward-referenced function), return the cached result. A second
     * check would misread the type_args inferred by the first as explicit
     * type args. */
    if (e->type) return e->type;
    ctx->in_callee_position = true;
    Type *ft = check_operand(ctx, e->call.func);
    ctx->in_callee_position = false;
    if (e->call.func->kind == EXPR_IDENT && e->call.func->ident.builtin_fn)
        return e->call.bare_inst ? check_fn_inst(ctx, e, e->call.func->ident.resolved_sym, ft)
                                 : check_builtin_fn_call(ctx, e);

    /* `name<Types>` with no call (parser-marked): an instance of a generic
     * function as a value. Of anything else it is an error. */
    if (e->call.bare_inst) {
        if (!type_is_error(ft)) {
            Symbol *sym = find_callee_symbol(ctx, e->call.func);
            const char *nm = e->call.func->kind == EXPR_IDENT ? e->call.func->ident.name
                           : e->call.func->kind == EXPR_FIELD ? e->call.func->field.name
                           : "?";
            if (sym && sym->is_generic && sym->kind == DECL_LET)
                return check_fn_inst(ctx, e, sym, ft);
            if (sym && sym->is_generic) {
                diag_error(e->loc,
                    "generic type '%s' cannot be used as a value", nm);
            } else {
                diag_error(e->loc,
                    "'%s' is not generic, so it takes no type arguments", nm);
            }
        }
        return poison(e);
    }

    if (type_is_error(ft)) { return poison(e); }

    /* Check if this is a union variant constructor: union_name.variant(payload) */
    if (ft->kind == TYPE_UNION && e->call.func->kind == EXPR_FIELD)
        return check_variant_call(ctx, e, ft);

    if (ft->kind != TYPE_FUNC && ft->kind != TYPE_C_FUNC) {
        diag_error(e->loc, "cannot call non-function type %s", type_name(ft));
        return poison(e);
    }

    /* A generic function call: either the type contains type vars or the
     * callee symbol is marked generic (for explicit-only type vars that don't
     * appear in parameter/return types, e.g. size_of('a)) */
    Symbol *callee_sym = find_callee_symbol(ctx, e->call.func);
    e->call.resolved_callee = callee_sym;
    bool callee_is_generic = callee_sym && callee_sym->is_generic;
    /* A function value whose type contains type vars is not a generic call:
     * a local (a parameter `f: ('a) -> 'b`), a field, or what any other
     * expression yields (`pick(f)(x)`, `fs[0](x)`). */
    ExprKind ck = e->call.func->kind;
    bool is_fn_value = ck == EXPR_IDENT ? e->call.func->ident.is_local
                     : ck == EXPR_FIELD || ck == EXPR_DEREF_FIELD ? !callee_sym : true;
    if ((type_contains_type_var(ft) || callee_is_generic) && !is_fn_value)
        return check_generic_call(ctx, e, ft, callee_sym);

    /* Normal (non-generic) call */
    Expr *fn = named_fn(e->call.func, callee_sym);
    if (!check_arg_names(e, fn)) return poison(e);
    if (ft->func.is_variadic) {
        if (e->call.arg_count < ft->func.param_count) {
            diag_error(e->loc, "expected at least %d arguments, got %d",
                ft->func.param_count, e->call.arg_count);
            return poison(e);
        }
    } else if (!check_arg_count(ctx, e, ft, fn)) {
        return poison(e);
    }
    bool arg_err = false;
    for (int i = 0; i < e->call.arg_count; i++) {
        Type *at = check_expr(ctx, e->call.args[i]);
        if (reject_unknown_value(ctx, e->call.args[i])) { arg_err = true; continue; }
        if (type_is_error(at)) { arg_err = true; continue; }
        /* Variadic args beyond fixed params: type-check the expr but skip param matching */
        if (i >= ft->func.param_count) continue;
        Type *pt = ft->func.param_types[arg_param_index(e, fn, i)];
        /* Inside a generic body a type variable on either side defers the
         * check to each instance (check_generic_call_args). */
        if (type_contains_type_var(at) || type_contains_type_var(pt))
            continue;
        if (!type_eq(at, pt)) {
            if (type_can_widen(at, pt)) {
                e->call.args[i] = wrap_widen(ctx, e->call.args[i], pt);
            } else {
                char *hint = defaults_hint(ctx, e->call.args[i], pt);
                diag_error(e->call.args[i]->loc, "%s: expected %s, got %s%s",
                    arg_display(e, i), type_name(pt), type_name(at),
                    hint ? hint : "");
                free(hint);
                arg_err = true;
            }
        }
    }
    if (arg_err) { return poison(e); }
    if (ft->kind == TYPE_C_FUNC) {
        e->call.is_indirect = true;   /* with no context argument */
        e->type = ft->func.return_type;
        return e->type;
    }
    if (!complete_args(ctx, e, fn, NULL, NULL)) return poison(e);

    /* Determine call mode: direct vs indirect */
    e->call.is_indirect = true;  /* default to indirect for function-type callees */
    Expr *cf = e->call.func;
    if (cf->kind == EXPR_IDENT && !cf->ident.is_local &&
        !(cf->ident.resolved_sym && decl_is_variable(cf->ident.resolved_sym->decl))) {
        e->call.is_indirect = false;  /* global function: direct */
    } else if (cf->kind == EXPR_FIELD && cf->field.codegen_name &&
               !(cf->field.resolved_member &&
                 decl_is_variable(cf->field.resolved_member->decl))) {
        e->call.is_indirect = false;  /* module function or extern: direct */
    }

    /* Extern calls skip the _ctx parameter */
    if (callee_sym && callee_sym->kind == DECL_EXTERN) {
        e->call.is_extern_call = true;
    }

    e->type = ft->func.return_type;
    return e->type;
}

/* ---- What a call does with what a function is given ----
 * A call is judged as if what the function does with its arguments were written
 * where the call is. Checking a function's body notes what its result points into of
 * the things it is given, and which of them it stores, and where (FnFlow), as sets that
 * name them. A call puts in the provenance of its arguments: the result takes
 * theirs, and a store is an assignment through the argument it goes to. A call of
 * a function value or an extern says nothing, and neither does one a function
 * makes of itself or of another in its recursive group: what those do is not known
 * until all are checked, and the order they are checked in must not show.
 *
 * What a closure captured it is given too, by the function around it: each call puts in
 * what the variables have there and then. A closure may also be called where nothing says
 * so, by a function value or from C, so what it does with its captures is judged once
 * more where it is made (check_made_closure). */

/* Whether `from`, a member of group `g`, calls `to` in the end. One whose body is
 * still being checked led here, so it does. */
static bool group_reaches(const RecGroup *g, Decl *from, const Decl *to) {
    if (from == to || !from->let.is_checked) return true;
    if (from->let.search == g->search) return false;        /* been there */
    from->let.search = g->search;
    for (const GroupCall *c = g->calls; c; c = c->next)
        if (c->from == from && group_reaches(g, c->to, to)) return true;
    return false;
}

/* Whether `fn`, declared as `callee` if it is no local one, calls the function being
 * checked, or is one around the code being checked. */
static bool is_recursive(CheckCtx *ctx, const Symbol *callee, const Expr *fn) {
    for (const LambdaCtx *lc = ctx->lambda_ctx; lc; lc = lc->parent)
        if (lc->fn == fn) return true;
    const Symbol *caller = ctx->active_fn_sym;
    if (!callee || !caller || !callee->decl || callee->decl->kind != DECL_LET) return false;
    Decl *to = callee->decl, *from = caller->decl;
    RecGroup *g = to->let.rec_group;
    if (!g || !from || g != from->let.rec_group) return false;
    bool known = false;
    for (const GroupCall *c = g->calls; c && !known; c = c->next)
        known = c->from == from && c->to == to;
    if (!known) {
        GroupCall *c = arena_alloc(ctx->arena, sizeof *c);
        *c = (GroupCall){ g->calls, from, to };
        g->calls = c;
    }
    g->search++;
    return group_reaches(g, to, from);
}

static bool is_recursive_call(CheckCtx *ctx, const Expr *e, const Expr *fn) {
    return is_recursive(ctx, e->call.resolved_callee, fn);
}

static FnFlow *flow_of(CheckCtx *ctx, Expr *fn) {
    if (!fn->func.flow) {
        fn->func.flow = arena_alloc(ctx->arena, sizeof(FnFlow));
        memset(fn->func.flow, 0, sizeof(FnFlow));
        fn->func.flow->param_count = fn->func.param_count;
    }
    return fn->func.flow;
}

/* The flow of the function around the code being checked, or NULL. */
static FnFlow *enclosing_flow(CheckCtx *ctx) {
    return ctx->lambda_ctx ? flow_of(ctx, owner_fn(ctx->lambda_ctx)->fn) : NULL;
}

/* How many things a function is given: see GivenSet. */
static int given_count(const FnFlow *flow) {
    return flow->param_count + 2 * flow->captured_count;
}

/* The record of `v`, captured by the closure being checked. The variable is thing
 * `*item` of those it is given, and the address of the variable the next. */
static CapturedVar *captured_var(CheckCtx *ctx, Variable v, int *item) {
    FnFlow *flow = enclosing_flow(ctx);
    int i = 0;
    while (i < flow->captured_count && flow->captured[i].name != v.b->codegen_name) i++;
    if (i == flow->captured_cap) {
        flow->captured_cap = i ? 2 * i : 4;
        CapturedVar *more = arena_alloc(ctx->arena, sizeof *more * (size_t)flow->captured_cap);
        if (i) memcpy(more, flow->captured, sizeof *more * (size_t)i);
        flow->captured = more;
    }
    if (i == flow->captured_count)
        flow->captured[flow->captured_count++] = (CapturedVar){ .name = v.b->codegen_name };
    if (item) *item = flow->param_count + 2 * i;
    return &flow->captured[i];
}

/* What variable `v` points into, or what is reached through that, to the code being
 * checked. */
static Provenance prov_of_value(CheckCtx *ctx, Variable v, bool held) {
    Provenance p = held ? v.b->elem_prov : v.b->prov;
    if (!v.captured || prov_is_fresh(p)) return p;
    /* The levels are of the loops around the closure, which cannot outlive one pass of
     * them: inside it, the value is on a stack that outlives the call. */
    Provenance known = prov_is_own_stack(p) ? prov_enclosing_at(v.depth, prov_loop_level(p))
                                            : prov_known(p);
    if (!(held ? type_holds_provenance(v.b->type) : type_has_provenance(v.b->type))) return known;
    int item;
    const CapturedVar *c = captured_var(ctx, v, &item);
    p = given_bit(4 * item + held, known);
    return c->stored_in ? merge_prov(p, held ? c->held : c->stored) : p;
}

/* The tag of a pointer to variable `v`. */
static Provenance prov_of_variable(CheckCtx *ctx, Variable v) {
    if (!v.captured) return prov_stack_at(v.b->decl_level);
    int item;
    captured_var(ctx, v, &item);
    return given_bit(4 * (item + 1), prov_enclosing_at(v.depth, v.b->decl_level));
}

/* The closure being checked stores `p` in the captured variable `v`, or in what that
 * points at. What this does to the variable is judged where the closure is made and
 * called; it is the closure's own code that has to see it here. */
static void note_captured_change(CheckCtx *ctx, Variable v, ProvPair p) {
    CapturedVar *c = captured_var(ctx, v, NULL);
    c->stored = c->stored_in ? merge_prov(c->stored, p.prov) : p.prov;
    c->held = c->stored_in ? merge_prov(c->held, p.elem_prov) : p.elem_prov;
    c->stored_in = true;
}

/* A value tagged `p` was stored in variable `v`, the `whole` of it or a part.
 * The analysis does not follow the order of statements: once a variable has held a
 * stack value on any checked path, every later read treats it as stack. merge_prov
 * only adds to that, so a store in one branch counts for the code after both. A part that
 * is stored somewhere safe says nothing of the rest. */
static void taint_variable(CheckCtx *ctx, Variable v, ProvPair p, bool whole) {
    if (!v.b) return;
    if (!whole && !prov_is_followed(p.prov)) p.prov = prov_of_value(ctx, v, false);
    if (!whole && !prov_is_followed(p.elem_prov)) p.elem_prov = prov_of_value(ctx, v, true);
    if (v.captured) {
        note_captured_change(ctx, v, p);
        return;
    }
    v.b->prov = merge_prov(v.b->prov, p.prov);
    v.b->elem_prov = merge_prov(v.b->elem_prov, p.elem_prov);
}

/* The same for one stored in what `v` points at. */
static void taint_contents(CheckCtx *ctx, Variable v, Provenance p) {
    if (!v.b) return;
    if (v.captured) note_captured_change(ctx, v, (ProvPair){ prov_of_value(ctx, v, false), p });
    else v.b->elem_prov = merge_prov(v.b->elem_prov, p);
}

static Applied *find_applied(const FnFlow *flow, int item) {
    Applied *a = flow ? flow->applied : NULL;
    while (a && a->item != item) a = a->next;
    return a;
}

/* The record of what the function being checked gives thing `item`, a function. */
static Applied *applied_of(CheckCtx *ctx, int item, int arg_count) {
    FnFlow *flow = enclosing_flow(ctx);
    Applied *a = find_applied(flow, item);
    if (a) return a;
    size_t size = sizeof *a + (size_t)arg_count * sizeof a->args[0];
    a = arena_alloc(ctx->arena, size);
    memset(a, 0, size);
    a->item = item;
    a->arg_count = arg_count;
    a->next = flow->applied;
    return flow->applied = a;
}

/* Which of the things the function being checked is given `v` is: a parameter or a
 * captured variable. -1 if neither. */
static int item_of_variable(CheckCtx *ctx, Variable v) {
    if (!v.b || !ctx->lambda_ctx) return -1;
    if (v.captured) {
        int item;
        captured_var(ctx, v, &item);
        return item;
    }
    const Expr *fn = owner_fn(ctx->lambda_ctx)->fn;
    for (int i = 0; i < fn->func.param_count; i++)
        if (fn->func.params[i].codegen_name == v.b->codegen_name) return i;
    return -1;
}

static int item_of(CheckCtx *ctx, const Expr *e) {
    if (e->kind != EXPR_IDENT || !e->ident.is_local) return -1;
    return item_of_variable(ctx, find_variable(ctx->scope, e->ident.codegen_name));
}

/* The call `e` is of a function value. One that the function being checked was given is
 * judged where that function is called: note what it is given, and tag what it returns. */
static void note_applied(CheckCtx *ctx, Expr *e) {
    if (!e->call.func->type || e->call.func->type->kind != TYPE_FUNC) return;
    int item = item_of(ctx, e->call.func);
    if (item < 0) return;
    Applied *a = applied_of(ctx, item, e->call.arg_count);
    for (int i = 0; i < e->call.arg_count; i++) {
        const Expr *arg = e->call.args[i];
        if (!type_has_provenance(arg->type)) continue;
        note_flow(&a->args[i].prov, arg->prov);
        note_flow(&a->args[i].held, arg->elem_prov);
        a->args[i].own = a->args[i].own || prov_is_own_stack(arg->prov);
    }
    if (type_has_provenance(e->type)) e->prov = prov_returned(item, false);
    if (type_holds_provenance(e->type)) e->elem_prov = prov_returned(item, true);
}

/* The function that the argument `arg` is known to be, with its symbol in `*sym`
 * unless it is a local one: a lambda, or the name of a function. */
static const Expr *argument_fn(const Expr *arg, const Symbol **sym) {
    *sym = NULL;
    while (arg->kind == EXPR_CAST && arg->cast.implicit) arg = arg->cast.operand;
    if (arg->kind == EXPR_FUNC) return arg;
    *sym = arg->kind == EXPR_FN_INST ? arg->fn_inst.sym : expr_symbol((Expr *)arg);
    return named_fn((Expr *)arg, *sym);
}

/* The argument of `call` for parameter `param` of `fn`. NULL if it has none, or there is
 * no call (check_made_closure). */
static Expr *argument_for(const Expr *call, const Expr *fn, int param) {
    for (int i = 0; call && i < call->call.arg_count; i++)
        if (arg_param_index(call, fn, i) == param) return call->call.args[i];
    return NULL;
}

/* Which variable thing `item` that the closure `flow` is of is given is, or is the
 * address of, to the code being checked. */
static Variable captured_by(CheckCtx *ctx, const FnFlow *flow, int item) {
    return find_variable(ctx->scope, flow->captured[(item - flow->param_count) / 2].name);
}

static bool is_captured_address(const FnFlow *flow, int item) {
    return item >= flow->param_count && (item - flow->param_count) % 2;
}

static Provenance prov_at_item(CheckCtx *ctx, const Expr *call, const Expr *fn, int item,
                               Provenance p);

/* What the set `p` of `fn` is where `call` calls it. */
static Provenance prov_of_set(CheckCtx *ctx, const Expr *call, const Expr *fn, Provenance p) {
    Provenance out = PROV_UNKNOWN;
    for (int i = 0; fn->func.flow && 4 * i < given_bits(p) && i < given_count(fn->func.flow); i++)
        out = merge_prov(out, prov_at_item(ctx, call, fn, i, p));
    return out;
}

/* The set `p` of a function that `fn` calls, one it was given, as a set of `fn`: `a` is
 * what `fn` gives it. */
static Provenance prov_passed_on(const Applied *a, Provenance p) {
    Provenance out = PROV_UNKNOWN;
    for (int k = 0; k < a->arg_count; k++) {
        if (prov_has(p, 4 * k)) note_flow(&out, a->args[k].prov);
        if (prov_has(p, 4 * k + 1)) note_flow(&out, a->args[k].held);
    }
    return out;
}

/* What thing `item` of those given to `fn`, a function, returned to it, or what that holds.
 * Unknown if it could be any function. */
static Provenance prov_returned_by(CheckCtx *ctx, const Expr *call, const Expr *fn, int item,
                                   bool held) {
    const FnFlow *flow = fn->func.flow;
    Applied *a = find_applied(flow, item);
    if (!a) return PROV_UNKNOWN;
    int own;
    if (item < flow->param_count) {
        const Expr *arg = argument_for(call, fn, item);
        if (!arg) return PROV_UNKNOWN;
        const Symbol *sym;
        const Expr *given = argument_fn(arg, &sym);
        if (given) {
            if (a->resolving[held] || !given->func.flow || is_recursive(ctx, sym, given))
                return PROV_UNKNOWN;
            Provenance p = held ? given->func.flow->result_held : given->func.flow->result;
            a->resolving[held] = true;      /* a fold gives f what f returned */
            Provenance out = prov_of_set(ctx, call, fn, prov_passed_on(a, p));
            for (int i = given->func.flow->param_count; i < given_count(given->func.flow); i++)
                out = merge_prov(out, prov_at_item(ctx, NULL, given, i, p));
            a->resolving[held] = false;
            return out;
        }
        own = item_of(ctx, arg);
    } else
        own = item_of_variable(ctx, captured_by(ctx, flow, item));
    return own >= 0 ? prov_returned(own, held) : PROV_UNKNOWN;
}

/* What thing `item` that `call` gives `fn` adds to the set `p` there: where it
 * points, what is reached through that, or, of a function, the same for
 * what it returned. */
static Provenance prov_at_item(CheckCtx *ctx, const Expr *call, const Expr *fn, int item,
                               Provenance p) {
    const FnFlow *flow = fn->func.flow;
    bool points = prov_has(p, 4 * item), reached = prov_has(p, 4 * item + 1);
    Provenance out = PROV_UNKNOWN;
    if ((points || reached) && item < flow->param_count) {
        const Expr *arg = argument_for(call, fn, item);
        if (arg && points && type_has_provenance(arg->type)) out = arg->prov;
        if (arg && reached && type_holds_provenance(arg->type))
            out = merge_prov(out, arg->elem_prov);
    } else if (points || reached) {
        Variable v = captured_by(ctx, flow, item);
        if (v.b && is_captured_address(flow, item)) {
            if (points) out = prov_of_variable(ctx, v);
            if (reached) out = merge_prov(out, merge_prov(prov_of_value(ctx, v, false),
                                                          prov_of_value(ctx, v, true)));
        } else if (v.b) {
            if (points) out = prov_of_value(ctx, v, false);
            if (reached) out = merge_prov(out, prov_of_value(ctx, v, true));
        }
    }
    for (int held = 0; held < 2; held++)
        if (prov_has(p, 4 * item + 2 + held))
            out = merge_prov(out, prov_returned_by(ctx, call, fn, item, held));
    return prov_is_followed(out) ? out : PROV_UNKNOWN;
}

/* What the tag `p`, of something in the function `fn`, is for the call. */
static Provenance prov_at_call(CheckCtx *ctx, const Expr *call, const Expr *fn, Provenance p) {
    if (!prov_is_given(p)) return p;
    return is_recursive_call(ctx, call, fn) ? PROV_UNKNOWN : prov_of_set(ctx, call, fn, p);
}

/* What a flow keeps of a tag: nothing of the function's own frame, and a tag that is no set
 * only for a captured variable's new value. */
static Provenance prov_kept(Provenance p, bool whole) {
    if (prov_is_given(p)) return prov_with_known(p, PROV_UNKNOWN);
    return whole && !prov_is_stack(p) ? p : PROV_UNKNOWN;
}

/* Note that the function being checked stores `s` in memory tagged `dest`. */
static void note_store(CheckCtx *ctx, SrcLoc loc, Provenance dest, const Stored *s) {
    FnFlow *flow = enclosing_flow(ctx);
    Provenance what = prov_kept(s->v.prov, s->whole), held = prov_kept(s->v.elem_prov, s->whole);
    Provenance into = prov_is_given(dest) ? prov_with_known(dest, PROV_UNKNOWN)
                    : prov_is_alloc(dest) ? PROV_ALLOC : dest;
    if (!flow || !(prov_is_given(into) || into == PROV_ALLOC || into == PROV_STATIC)) return;
    if (!s->whole && !prov_is_given(what) && !prov_is_given(held)) return;
    FlowStore **end = &flow->stores;
    while (*end && ((*end)->into != into || (*end)->whole != s->whole)) end = &(*end)->next;
    FlowStore *st = *end;
    if (st) {
        st->what = merge_prov(st->what, what);
        st->held = merge_prov(st->held, held);
        st->lent = st->lent && s->lent;
        return;
    }
    st = *end = arena_alloc(ctx->arena, sizeof *st);
    *st = (FlowStore){ .loc = loc, .into = into, .what = what, .held = held,
                       .whole = s->whole, .lent = s->lent };
}

/* Note a pointer into the frame of the function being checked stored through a
 * pointer into it: which binding holds it now is not known. */
static void note_frame_link(CheckCtx *ctx) {
    for (LambdaCtx *lc = ctx->lambda_ctx; lc; lc = lc->parent) lc->fn->func.links_frame = true;
}

/* What `e` is the address of, as written: x in `&x` or `some(&x)`. NULL if it is no such. */
static const Expr *written_address(const Expr *e) {
    while (e->kind == EXPR_SOME || (e->kind == EXPR_CAST && e->cast.implicit))
        e = e->kind == EXPR_SOME ? e->some_expr.value : e->cast.operand;
    return e->kind == EXPR_UNARY_PREFIX && e->unary_prefix.op == TOK_AMP
         ? e->unary_prefix.operand : NULL;
}

/* Whether lvalue `lv` lies in the copy a closure has of a `let` it captured. */
static bool in_captured_copy(const Expr *lv) {
    while (lv->kind == EXPR_FIELD || lv->kind == EXPR_GUARD ||
           (lv->kind == EXPR_INDEX && lv->index.object->type &&
            lv->index.object->type->kind == TYPE_STRUCT))
        lv = lv->kind == EXPR_FIELD ? lv->field.object
           : lv->kind == EXPR_GUARD ? lv->guard.body : lv->index.object;
    return lv->kind == EXPR_IDENT && lv->ident.is_capture;
}

/* The address of a local, written where it is stored in memory that was there before the
 * call, says that the function answers for how long it is kept. That of a closure's copy
 * does not: it reads as the address of the variable, which lasts longer. */
static bool is_lent_address(const Expr *e) {
    const Expr *lv = written_address(e);
    return lv && !in_captured_copy(lv);
}

/* Note that the function lends memory of its frame, which then has to stay for the calls
 * it makes. */
static bool lend_frame(CheckCtx *ctx) {
    for (LambdaCtx *lc = ctx->lambda_ctx; lc; lc = lc->parent) lc->fn->func.lends_frame = true;
    return true;
}

/* ---- Where a stack value may be stored ---- */

typedef enum {
    LASTS,              /* the store is fine: the value lasts as long */
    IN_STATIC, IN_ALLOC,
    IN_OLDER,           /* memory that was there before the call */
    IN_ENCLOSING,       /* a variable of a function around the closure */
    PAST_ITERATION,
} Outlives;

/* Whether memory tagged `dest` outlives the value tagged `p` stored in it, and how. */
static Outlives outlives(CheckCtx *ctx, Provenance p, bool lent, Provenance dest) {
    if (!prov_is_stack(p)) return LASTS;
    if (prov_known(dest) == PROV_STATIC) return IN_STATIC;
    if (prov_is_alloc(dest)) return IN_ALLOC;
    if (prov_is_own_stack(p)) {
        if (prov_is_enclosing(dest)) return IN_ENCLOSING;
        if (prov_is_older(dest) && !(lent && lend_frame(ctx))) return IN_OLDER;
    }
    if (prov_rank(p) <= prov_rank(dest)) return LASTS;
    return prov_same_frame(p, dest) ? PAST_ITERATION : IN_ENCLOSING;
}

/* How an error names memory that was there before the call. */
static const char *older_memory(CheckCtx *ctx, Provenance dest) {
    const FnFlow *flow = enclosing_flow(ctx);
    for (int i = 0; i < flow->param_count; i++)
        if (prov_has(dest, 4 * i) || prov_has(dest, 4 * i + 1)) return "memory the caller passed in";
    return "memory that a captured variable points at";
}

static void report_kept_element(SrcLoc loc) {
    diag_error(loc, "this keeps an element the sequence made in its own frame, which it "
        "reuses for the next one and which is gone when it ends; copy each element first "
        "with alloc_copy(...), in the sequence or in a seq.map over it");
}

/* Judge the store of `s`, of type `t`, in memory tagged `dest`, and report one that may not
 * be. `op` is the atomic operation that does it, if one does, and `place` what an
 * assignment stores in. */
static bool check_store(CheckCtx *ctx, SrcLoc loc, const char *op, const Stored *s, Type *t,
                        Provenance dest, const char *place) {
    Provenance p = s->v.prov;
    if (s->by != BY_ASSIGNMENT) p = merge_prov(p, s->v.elem_prov);
    if (prov_is_fresh(p) && s->by != BY_ASSIGNMENT && !prov_is_fresh(dest)) {
        report_kept_element(loc);
        return false;
    }
    Outlives how = outlives(ctx, p, s->lent, dest);
    if (how == LASTS) return true;
    if ((s->by == BY_CALLEE || s->by == BY_CLOSURE) && t->kind == TYPE_FUNC &&
        !prov_is_stack(s->from->prov)) {
        /* what is stored is not the function but what it returned */
        Type *rt = t->func.return_type;
        diag_error(loc, "this function returns stack-allocated %s here, which is then "
            "stored in memory that outlives it; %s", type_name(rt), heap_advice(s->from, rt));
        return false;
    }
    if (how == PAST_ITERATION && s->by != BY_ARGUMENT) {
        report_iteration_escape(loc, s->from, t);
        return false;
    }
    bool gone = how == IN_OLDER || how == IN_ENCLOSING;
    const char *made = gone && prov_is_own_stack(p) ? " made in this call" : "";
    const char *where = how == IN_STATIC ? "static" : how == IN_ALLOC ? "heap-allocated"
                      : how == IN_OLDER ? older_memory(ctx, dest)
                      : how == IN_ENCLOSING ? "a variable of the enclosing function"
                      : "a place that outlives the loop iteration";
    const char *memory = how == IN_STATIC || how == IN_ALLOC ? " memory" : "";
    const char *dies = gone ? ", and it dies when the call returns" : "";
    /* The address of a captured variable is not one written at the store: s->lent is. */
    Expr *named = s->by == BY_CLOSURE && s->from->kind == EXPR_UNARY_PREFIX
                ? s->from->unary_prefix.operand : s->from;
    const char *advice = how == IN_OLDER ? lend_advice(named, t) : heap_advice(named, t);
    switch (s->by) {
    case BY_ASSIGNMENT: {
        const char *sep = op ? " " : "";
        if (!op) op = "";
        if (!gone)
            diag_error(loc, "%s%scannot store stack-allocated %s in %s %s", op, sep, type_name(t),
                       where, place);
        else if (t->kind == TYPE_FUNC)
            diag_error(loc, "%s%scannot store a capturing closure%s in %s: its context dies when "
                       "the call returns; %s", op, sep, made, where, advice);
        else
            diag_error(loc, "%s%scannot store stack-allocated %s%s in %s: it dies when the call "
                       "returns; %s", op, sep, type_name(t), made, where, advice);
        break;
    }
    case BY_CALLEE:
        diag_error(loc, "cannot pass stack-allocated %s%s here: this function stores it in %s%s%s; "
                   "%s", type_name(t), made, where, memory, dies, advice);
        break;
    case BY_CLOSURE:
        if (named == s->from)
            diag_error(loc, "this closure stores '%s', stack-allocated %s%s, in %s%s%s; %s",
                       named->ident.name, type_name(t), made, where, memory, dies, advice);
        else
            diag_error(loc, "this closure stores the address of '%s'%s in %s%s%s; %s",
                       named->ident.name, *made ? ", a variable of this call," : "", where, memory, dies, advice);
        break;
    case BY_ARGUMENT:
        diag_error(loc, "this function is given stack-allocated memory here, and stores it in "
                   "%s%s%s", where, memory, dies);
        break;
    }
    return false;
}

/* The call stored a value tagged `p` in what `arg` points at, or, when `held`,
 * further in: the binding there holds it from now on. */
static void taint_argument(CheckCtx *ctx, Expr *arg, bool held, Provenance p) {
    while (arg->kind == EXPR_CAST && arg->cast.implicit) arg = arg->cast.operand;
    const Expr *root = arg;
    bool address = arg->kind == EXPR_UNARY_PREFIX && arg->unary_prefix.op == TOK_AMP;
    if (address) root = arg->unary_prefix.operand;
    bool contents = held || !address;
    if (contents && prov_is_stack(p)) note_frame_link(ctx);
    for (;;) {
        if (root->kind == EXPR_GUARD) root = root->guard.body;
        else if (root->kind == EXPR_FIELD && !root->field.resolved_member) root = root->field.object;
        else if (root->kind == EXPR_SLICE) root = root->slice.object;
        else if (root->kind == EXPR_INDEX) { root = root->index.object; contents = true; }
        else if (captured_variable(root) != root) root = captured_variable(root);
        else break;
    }
    if (root->kind != EXPR_IDENT || !root->ident.is_local) return;
    Variable v = find_variable(ctx->scope, root->ident.codegen_name);
    if (contents) taint_contents(ctx, v, p);
    else taint_variable(ctx, v, (ProvPair){ p, PROV_UNKNOWN }, false);
}

/* ---- Tail calls a function makes of itself ----
 * One of these starts the function's body over in the frame it has, as a loop
 * starts its next iteration, so it is not one when an argument may point into
 * the frame, or a defer still has to run. */

typedef struct {
    SelfFn self;
    bool tail;          /* the function returns the value of what is walked */
    bool pending;       /* a defer is to run after it */
} TailWalk;

static void mark_self_tail(Expr *e, TailWalk w);

static void mark_self_tail_child(Expr *child, void *ctx) {
    TailWalk w = *(TailWalk *)ctx;
    w.tail = false;
    mark_self_tail(child, w);
}

static void mark_self_tail_block(Expr **stmts, int count, TailWalk w) {
    bool tail = w.tail;
    for (int i = 0; i < count; i++) {
        w.tail = tail && i == count - 1;
        mark_self_tail(stmts[i], w);
        if (stmts[i]->kind == EXPR_DEFER) w.pending = true;
    }
}

static bool argument_needs_frame(const Expr *arg, const Expr *fn) {
    if (!type_has_provenance(arg->type)) return false;
    if (prov_is_own_stack(arg->prov)) return true;
    if (type_holds_provenance(arg->type) && prov_is_own_stack(arg->elem_prov)) return true;
    if (!fn->func.links_frame || prov_known(arg->prov) == PROV_STATIC) return false;
    for (int i = 0; arg->kind == EXPR_IDENT && i < fn->func.param_count; i++)
        if (fn->func.params[i].codegen_name == arg->ident.codegen_name) return false;
    return true;
}

static void mark_self_tail(Expr *e, TailWalk w) {
    if (!e) return;
    switch (e->kind) {
    case EXPR_FUNC: case EXPR_DEFER:
        return;
    case EXPR_BLOCK:
        mark_self_tail_block(e->block.stmts, e->block.count, w);
        return;
    case EXPR_GUARD:
        mark_self_tail(e->guard.body, w);
        return;
    case EXPR_IF:
        mark_self_tail_child(e->if_expr.cond, &w);
        mark_self_tail(e->if_expr.then_body, w);
        mark_self_tail(e->if_expr.else_body, w);
        return;
    case EXPR_MATCH:
        mark_self_tail_child(e->match_expr.subject, &w);
        for (int i = 0; i < e->match_expr.arm_count; i++) {
            MatchArm *arm = &e->match_expr.arms[i];
            mark_self_tail_child(arm->guard, &w);
            mark_self_tail_block(arm->body, arm->body_count, w);
        }
        return;
    case EXPR_LOOP:
        w.tail = false;
        mark_self_tail_block(e->loop_expr.body, e->loop_expr.body_count, w);
        return;
    case EXPR_FOR:
        mark_self_tail_child(e->for_expr.iter, &w);
        mark_self_tail_child(e->for_expr.range_end, &w);
        w.tail = false;
        mark_self_tail_block(e->for_expr.body, e->for_expr.body_count, w);
        return;
    case EXPR_RETURN:
        w.tail = true;
        mark_self_tail(e->return_expr.value, w);
        return;
    case EXPR_CALL:
        if (w.tail && !w.pending && sr_is_self_call(e, &w.self)) {
            Expr *fn = (Expr *)w.self.fn;
            bool needs = fn->func.lends_frame || e->call.arg_count != fn->func.param_count;
            for (int i = 0; i < e->call.arg_count && !needs; i++)
                needs = argument_needs_frame(e->call.args[i], fn);
            if (!needs) e->call.is_self_tail = fn->func.has_self_tail = true;
        }
        break;
    default:
        break;
    }
    expr_for_each_child(e, mark_self_tail_child, &w);
}

/* ---- Judging what a function stores ---- */

/* A use of variable `v`, or its address, for a message. */
static Expr *variable_use(CheckCtx *ctx, Variable v, bool address, SrcLoc loc) {
    Expr *use = seq_typed(ctx, EXPR_IDENT, loc, v.b->type);
    use->ident.name = v.b->name;
    use->prov = prov_of_value(ctx, v, false);
    if (!address) return use;
    Expr *e = seq_typed(ctx, EXPR_UNARY_PREFIX, loc, type_pointer(ctx->arena, v.b->type));
    e->unary_prefix.op = TOK_AMP;
    e->unary_prefix.operand = use;
    e->prov = prov_of_variable(ctx, v);
    return e;
}

/* What thing `item` that `call` gives `fn` adds to the stored sets `what`. False if
 * nothing that is followed. */
static bool stored_from(CheckCtx *ctx, const Expr *call, const Expr *fn, int item, ProvPair what,
                        SrcLoc loc, Stored *s) {
    const FnFlow *flow = fn->func.flow;
    s->v.prov = prov_at_item(ctx, call, fn, item, what.prov);
    s->v.elem_prov = prov_at_item(ctx, call, fn, item, what.elem_prov);
    if (s->v.prov == PROV_UNKNOWN && s->v.elem_prov == PROV_UNKNOWN) return false;
    if (item < flow->param_count) {
        Expr *arg = argument_for(call, fn, item);
        bool reached = prov_has(what.prov, 4 * item + 1) || prov_has(what.elem_prov, 4 * item + 1);
        s->by = BY_CALLEE;
        s->from = arg;
        s->lent = is_lent_address(arg) && !(reached && prov_is_stack(arg->elem_prov));
    } else {
        s->by = BY_CLOSURE;
        s->from = variable_use(ctx, captured_by(ctx, flow, item), is_captured_address(flow, item),
                               loc);
    }
    return true;
}

/* Judge the store of `s` in what the set `into` of `fn` is where `call` calls it, or in
 * static memory or memory from alloc, and let the variables there know. `item` is which
 * of the things `fn` is given `s` comes from, or -1: nothing is said of a thing stored
 * in itself. */
static bool store_into(CheckCtx *ctx, SrcLoc loc, const Expr *call, const Expr *fn,
                       Provenance into, int item, const Stored *s) {
    Type *t = s->from ? s->from->type : NULL;
    Provenance p = merge_prov(s->v.prov, s->v.elem_prov);
    Stored part = *s;
    part.v = (ProvPair){ p, PROV_UNKNOWN };
    part.whole = false;
    if (!prov_is_given(into)) {
        /* What a function puts on the heap may be gone before it returns. */
        if (into == PROV_ALLOC && prov_is_fresh(p)) {
            report_kept_element(loc);
            return false;
        }
        if (into == PROV_STATIC && !check_store(ctx, loc, NULL, &part, t, into, NULL)) return false;
        note_store(ctx, loc, into, &part);
        return true;
    }
    const FnFlow *flow = fn->func.flow;
    for (int i = 0; 4 * i < given_bits(into) && i < given_count(flow); i++) {
        bool captured = i >= flow->param_count;
        if (i == item || (captured && item >= flow->param_count &&
                          (i - flow->param_count) / 2 == (item - flow->param_count) / 2)) continue;
        for (int held = 0; held < 2; held++) {
            if (!prov_has(into, 4 * i + held)) continue;
            Expr *to = captured ? NULL : argument_for(call, fn, i);
            Variable v = captured ? captured_by(ctx, flow, i) : (Variable){0};
            if (!to && !v.b) continue;
            bool itself = captured && is_captured_address(flow, i) && !held;
            Provenance dest = to ? to->prov
                            : is_captured_address(flow, i) ? prov_of_variable(ctx, v)
                            : prov_of_value(ctx, v, false);
            if (!check_store(ctx, loc, NULL, &part, t, dest, NULL)) return false;
            /* Further in is still older memory only if the thing itself is: a new
             * list may hold an allocator of the caller's. */
            note_store(ctx, loc, held ? prov_through(dest) : dest, itself ? s : &part);
            if (to) taint_argument(ctx, to, held, p);
            else if (itself) taint_variable(ctx, v, s->v, s->whole);
            else {
                if (prov_is_stack(p)) note_frame_link(ctx);
                taint_contents(ctx, v, p);
            }
        }
    }
    return true;
}

/* What the store `st` leaves in a variable whatever the function was given: as much as is
 * known of a value that is not followed. */
static Stored stored_anyway(const FlowStore *st) {
    return (Stored){ .by = BY_CLOSURE, .whole = true,
                     .v = { prov_is_given(st->what) ? PROV_UNKNOWN : st->what,
                            prov_is_given(st->held) ? PROV_UNKNOWN : st->held } };
}

/* Judge the stores in the flow of `fn` for `call`, or for where it is made if NULL. */
static void judge_stores(CheckCtx *ctx, const Expr *call, const Expr *fn) {
    const FnFlow *flow = fn->func.flow;
    const Expr *bad = NULL;
    for (FlowStore *st = flow->stores; st; st = st->next) {
        if (st->whole) {
            Stored s = stored_anyway(st);
            store_into(ctx, st->loc, call, fn, st->into, -1, &s);
        }
        for (int i = 0; i < given_count(flow); i++) {
            bool captured = i >= flow->param_count;
            Stored s = { .whole = st->whole, .lent = st->lent };
            SrcLoc loc = call ? call->loc : st->loc;
            if ((captured && st->reported) ||
                !stored_from(ctx, call, fn, i, (ProvPair){ st->what, st->held }, loc, &s) ||
                s.from == bad) continue;
            if (store_into(ctx, captured ? loc : s.from->loc, call, fn, st->into, i, &s)) continue;
            if (captured) st->reported = true;
            else bad = s.from;
        }
    }
}

/* `fn`, called by `call`, calls the function `given` that is its argument `arg`, and gives
 * it what `a` says. Judge a store `s` in the flow of `given`, in `into` there. `item` and `of`:
 * what `s` comes from, and the function that was given it. */
static bool store_applied(CheckCtx *ctx, const Expr *call, const Expr *fn, const Applied *a,
                          const Expr *arg, const Expr *given, Provenance into, int item,
                          const Expr *of, const Stored *s) {
    if (!store_into(ctx, arg->loc, NULL, given, into, of == given ? item : -1, s)) return false;
    for (int k = 0; k < a->arg_count; k++) {
        if (a->args[k].own) continue;
        for (int held = 0; held < 2; held++) {
            if (!prov_has(into, 4 * k + held)) continue;
            Provenance to = held ? merge_prov(prov_through(a->args[k].prov), a->args[k].held)
                                 : a->args[k].prov;
            if (!prov_is_older(to)) {
                if (!prov_is_fresh(merge_prov(s->v.prov, s->v.elem_prov))) continue;
                report_kept_element(arg->loc);
                return false;
            }
            if (!store_into(ctx, arg->loc, call, fn, to, of == fn ? item : -1, s)) return false;
        }
    }
    return true;
}

/* Judge all that `given` stores, for a call of it by `fn` (store_applied). */
static bool judge_applied(CheckCtx *ctx, const Expr *call, const Expr *fn, const Applied *a,
                          Expr *arg, const Expr *given) {
    const FnFlow *flow = given->func.flow;
    for (FlowStore *st = flow->stores; st; st = st->next) {
        if (st->whole) {
            Stored s = stored_anyway(st);
            store_into(ctx, arg->loc, NULL, given, st->into, -1, &s);
        }
        /* What lasts as long as the call of `given`: it may not stay. */
        for (int k = 0; k < a->arg_count; k++) {
            if (!a->args[k].own || !prov_has(st->what, 4 * k)) continue;
            bool stays = st->into == PROV_STATIC;
            for (int i = flow->param_count; i < given_count(flow) && !stays; i++)
                stays = prov_has(st->into, 4 * i) || prov_has(st->into, 4 * i + 1);
            for (int i = 0; i < a->arg_count && !stays; i++)
                stays = (prov_has(st->into, 4 * i) || prov_has(st->into, 4 * i + 1)) &&
                        !a->args[i].own && prov_is_older(a->args[i].prov);
            if (!stays) continue;
            diag_error(arg->loc, "this function is given memory in the frame of the function that "
                "calls it, and stores it in a place that outlives that call");
            return false;
        }
        ProvPair passed = { prov_passed_on(a, st->what), prov_passed_on(a, st->held) };
        for (int i = 0; i < given_count(fn->func.flow); i++) {
            Stored s = { .whole = st->whole };
            if (!stored_from(ctx, call, fn, i, passed, arg->loc, &s)) continue;
            s.by = BY_ARGUMENT;
            s.from = arg;
            s.lent = false;
            if (!store_applied(ctx, call, fn, a, arg, given, st->into, i, fn, &s)) return false;
        }
        for (int i = flow->param_count; i < given_count(flow) && !st->reported; i++) {
            Stored s = { .whole = st->whole, .lent = st->lent };
            if (!stored_from(ctx, NULL, given, i, (ProvPair){ st->what, st->held }, arg->loc, &s) ||
                store_applied(ctx, call, fn, a, arg, given, st->into, i, given, &s)) continue;
            st->reported = true;
            return false;
        }
    }
    return true;
}

/* If thing `item` that `call` gives `fn` is a function, judge what that does with what `fn`
 * gives it. */
static bool check_applied(CheckCtx *ctx, const Expr *call, const Expr *fn, int item) {
    const FnFlow *flow = fn->func.flow;
    const Applied *a = find_applied(flow, item);
    if (!a) return true;
    Expr *arg = NULL;
    const Expr *given = NULL;
    const Symbol *sym = NULL;
    int own;
    if (item < flow->param_count) {
        arg = argument_for(call, fn, item);
        if (!arg) return true;
        given = argument_fn(arg, &sym);
        own = given ? -1 : item_of(ctx, arg);
    } else
        own = item_of_variable(ctx, captured_by(ctx, flow, item));
    if (own >= 0) {     /* handed on: judged at the call of the function being checked */
        Applied *on = applied_of(ctx, own, a->arg_count);
        for (int k = 0; k < a->arg_count && k < on->arg_count; k++) {
            note_flow(&on->args[k].prov, prov_of_set(ctx, call, fn, a->args[k].prov));
            note_flow(&on->args[k].held, prov_of_set(ctx, call, fn, a->args[k].held));
            on->args[k].own = on->args[k].own || a->args[k].own;
        }
        return true;
    }
    if (!given || !given->func.flow || is_recursive(ctx, sym, given)) return true;
    return judge_applied(ctx, call, fn, a, arg, given);
}

/* Judge the call `e` of `fn` by what `fn` does with what it is given. */
static void check_call_flow(CheckCtx *ctx, Expr *e, const Expr *fn) {
    const FnFlow *flow = fn->func.flow;
    if (!flow || is_recursive_call(ctx, e, fn)) return;
    /* An element in its sequence's own frame is gone once the function has
     * moved on, wherever it was kept. */
    Provenance kept = PROV_UNKNOWN;
    note_flow(&kept, flow->result);
    note_flow(&kept, flow->result_held);
    for (const FlowStore *st = flow->stores; st; st = st->next) {
        note_flow(&kept, st->what);
        note_flow(&kept, st->held);
    }
    for (int i = 0; i < flow->param_count; i++)
        if (prov_is_fresh(prov_at_item(ctx, e, fn, i, kept))) {
            report_kept_element(e->loc);
            return;
        }
    for (int i = 0; i < given_count(flow); i++)
        if (!check_applied(ctx, e, fn, i)) return;
    judge_stores(ctx, e, fn);
    if (type_has_provenance(e->type)) {
        e->prov = prov_at_call(ctx, e, fn, flow->result);
        e->elem_prov = prov_at_call(ctx, e, fn, flow->result_held);
    }
}

/* Judge the closure `fn` by what it does with what it captured, where it is made: it may
 * be called where nothing says so. */
static void check_made_closure(CheckCtx *ctx, const Expr *fn) {
    const FnFlow *flow = fn->func.flow;
    if (!flow) return;
    for (int i = flow->param_count; i < given_count(flow); i++) check_applied(ctx, NULL, fn, i);
    judge_stores(ctx, NULL, fn);
}

/* A call: a variant constructor, a generic call (inferring its type
 * arguments and checking the instance), or a plain call of a function,
 * function value or extern. */
static Type *check_call(CheckCtx *ctx, Expr *e) {
    if (e->type) return e->type;
    bool direct = ctx->seq_direct;
    ctx->seq_direct = false;
    if (e->call.is_seq_run) return check_seq_run(ctx, e);
    Type *t = check_plain_call(ctx, e);
    if (ctx->inferring || e->kind != EXPR_CALL) return t;
    const Expr *fn = named_fn(e->call.func, e->call.resolved_callee);
    if (!fn) {
        note_applied(ctx, e);
        return t;
    }
    if (ctx->lambda_ctx && ctx->lambda_ctx->fn == fn) ctx->lambda_ctx->calls_self = true;
    check_call_flow(ctx, e, fn);
    if (!fn->func.is_seq || !seq_elem(t)) return t;
    if (!direct) return make_seq(ctx, e);
    e->call.is_seq_run = true;      /* once seq_run gives it the consumer */
    return t;
}

/* A member of a module reached through `mod_sym` (`mod.member`,
 * `a.b.member`): a let, extern, type or nested module, or a variant of the
 * module's companion union or enum. `mod_owner` is the members table holding
 * `mod_sym`, where a chain's companion type is a sibling. */
static Type *check_module_member(CheckCtx *ctx, Expr *e, Symbol *mod_sym,
                                 SymbolTable *mod_owner) {
    Symbol *member = symtab_lookup(mod_sym->members, e->field.name);
    Symbol *module_half = symtab_lookup_kind(mod_sym->members, e->field.name, DECL_MODULE);
    if (module_half && !member_visible(ctx, module_half)) module_half = NULL;
    if (member && !member_visible(ctx, member)) {
        /* The private half of a companion pair stays behind; the other half
         * is a member of its own. */
        Symbol *half = member->kind == DECL_MODULE
            ? symtab_lookup_type(mod_sym->members, e->field.name) : module_half;
        if (half && member_visible(ctx, half)) member = half;
    }
    if (!member) {
        /* Companion type fallback: if a union or enum shares the module's
         * name, the field may name one of its variants, as in
         * shape.circle(r) where "shape" is both a module and a union (or an
         * enum's `count`). Uses the EXPR_IDENT's resolved_sym rather than
         * re-resolving. */
        Symbol *companion = NULL;
        if (e->field.object->kind == EXPR_IDENT &&
            e->field.object->ident.resolved_sym &&
            (e->field.object->ident.resolved_sym->kind == DECL_UNION ||
             e->field.object->ident.resolved_sym->kind == DECL_STRUCT ||
             e->field.object->ident.resolved_sym->kind == DECL_ENUM))
            companion = e->field.object->ident.resolved_sym;
        /* For EXPR_FIELD chains (outer.shape.variant), the companion type
         * is a sibling of the module in the parent's members table */
        if (!companion && mod_owner)
            companion = symtab_lookup_type(mod_owner, mod_sym->name);
        Type *ct = companion ? companion->type : NULL;
        bool of_union = ct && ct->kind == TYPE_UNION && type_union_variant(ct, e->field.name);
        bool of_enum = ct && ct->kind == TYPE_ENUM && enum_has_member(ct, e->field.name);
        if ((of_union || of_enum) && !member_visible(ctx, companion)) {
            report_private_member(e->loc, companion);
            return poison(e);
        }
        if (of_union) return check_union_variant_ref(ctx, e, companion, ct);
        if (of_enum) return check_enum_member(ctx, e, ct);
        diag_error(e->loc, "module '%s' has no member '%s'",
            mod_sym->name, e->field.name);
        return poison(e);
    }
    if (!member_visible(ctx, member)) {
        report_private_member(e->loc, member);
        return poison(e);
    }
    /* Record the resolved member so editor queries (go-to-definition) can
     * reach its declaration, for every member kind below, and the module
     * half of a companion pair so a chain can continue through it. */
    e->field.resolved_member = member;
    if (member->kind != DECL_MODULE) e->field.companion_module = module_half;
    /* Submodule access: return void sentinel for further chaining */
    if (member->kind == DECL_MODULE) {
        e->type = type_void();
        return e->type;
    }
    /* Enum type member m.E resolves to the enum type itself, for a
     * following .variant / .count access. Enums take no type args. */
    if (member->kind == DECL_ENUM) {
        if (e->field.type_arg_count > 0) {
            diag_error(e->loc, "enum types take no type arguments");
            return poison(e);
        }
        e->type = member->type;
        return e->type;
    }
    /* Struct/union type member, instantiated if type args are present */
    if (member->kind == DECL_STRUCT || member->kind == DECL_UNION) {
        if (member->is_generic && e->field.type_arg_count > 0) {
            e->type = instantiate_written(ctx, member, member->name, e->field.type_args,
                                          e->field.type_arg_count, e->loc);
            return type_is_error(e->type) ? poison(e) : e->type;
        }
        e->type = member->type;
        return e->type;
    }
    /* Extern member: use raw C name */
    if (member->kind == DECL_EXTERN) {
        e->field.codegen_name = member->decl->ext.name;
        e->field.is_extern_const = (member->type && member->type->kind != TYPE_FUNC);
        e->type = member->type;
        return e->type;
    }
    /* Let member: set codegen_name */
    if (member->decl && member->decl->kind == DECL_LET) {
        e->field.codegen_name = member->decl->let.codegen_name;
    }
    /* Checked in its own module's scope, so stub names in its signature
     * (`pcg_random*` inside std::random.pcg_random.next_u32) resolve
     * against its declaration context, not the caller's. */
    if (!member->type && member->decl && member->decl->kind == DECL_LET &&
        !check_let_on_demand(ctx, member))
        return report_let_cycle(e, arena_sprintf(ctx->arena, "%s.%s", mod_sym->name,
                                                 e->field.name), false);
    if (!member->type) {
        diag_error(e->loc, "use of '%s.%s' before its type is resolved",
            mod_sym->name, e->field.name);
        return poison(e);
    }
    e->type = member->type;
    return e->type;
}

/* A member of a type name: an enum's variant or count, a union variant
 * constructor, or an error for any other type name. NULL when the object
 * is not a type name. */
static Type *check_type_name_member(CheckCtx *ctx, Expr *e, Type *obj_type) {
    /* Enum type name: E.variant construction or the E.count type property.
     * Only when the object denotes the type (a resolved enum symbol or a
     * module-member chain m.E); a field access on an enum value falls
     * through to the non-struct error. */
    if (obj_type->kind == TYPE_ENUM &&
        ((e->field.object->kind == EXPR_IDENT &&
          e->field.object->ident.resolved_sym &&
          e->field.object->ident.resolved_sym->kind == DECL_ENUM) ||
         (e->field.object->kind == EXPR_FIELD &&
          e->field.object->field.resolved_member &&
          e->field.object->field.resolved_member->kind == DECL_ENUM)))
        return check_enum_member(ctx, e, obj_type);

    /* An EXPR_IDENT naming a union type: variant construction (via the
     * stored resolved_sym, no re-resolution). */
    if (e->field.object->kind == EXPR_IDENT && obj_type->kind == TYPE_UNION) {
        Symbol *sym = e->field.object->ident.resolved_sym;
        if (sym && sym->kind == DECL_UNION && sym->type && sym->type->kind == TYPE_UNION)
            return check_union_variant_ref(ctx, e, sym, sym->type);
    }

    /* The object names a union type (e.g. module.union_name.variant). It
     * must name the type: a field access on a union value `x.b` is not
     * construction, and reading it as one would build a fresh `u.b` and
     * discard `x`. A value falls through to check_value_field's error. */
    if (obj_type->kind == TYPE_UNION && expr_is_type_ref(e->field.object)) {
        /* The union's symbol, recorded when the object was checked. For a
         * module-qualified generic union the parser puts the type arguments
         * on this outer node (m.union_name<Types>.variant). */
        Symbol *usym = expr_symbol(e->field.object);
        if (usym && usym->kind != DECL_UNION) usym = NULL;
        return check_union_variant_ref(ctx, e, usym, obj_type);
    }

    /* Any type-name object still unclaimed here is an error. Companion
     * module members, union variant construction, and enum variants and
     * `count` all returned above, so what remains is a member access that
     * needs a value, most commonly a struct field spelled on the type name
     * (`point.x`). Otherwise the bare type name would reach the value-field
     * path and be emitted to C as an undeclared identifier. */
    if (expr_is_type_ref(e->field.object)) {
        diag_error(e->loc, "type '%s' has no member '%s'; fields are "
            "accessed on a value of the type, not the type name",
            type_name(obj_type), e->field.name);
        return poison(e);
    }
    return NULL;
}

/* A field of a value: a slice's len and ptr, an option's or result's
 * tests, or a struct field, through one pointer level. (A tuple's elements
 * are indexed, not named.) */
static Type *check_value_field(CheckCtx *ctx, Expr *e, Type *obj_type) {
    obj_type = resolve_type(ctx, obj_type);

    /* A slice's len and ptr, an option's or result's tests. */
    Type *member = type_builtin_member_type(ctx->arena, obj_type, e->field.name);
    if (member) {
        e->type = member;
        if (member->kind == TYPE_POINTER)
            inherit_prov(e, e->field.object);   /* .ptr points at the same elements */
        return e->type;
    }
    if (obj_type->kind == TYPE_OPTION || obj_type->kind == TYPE_RESULT) {
        diag_error(e->loc, "%s type has no field '%s'",
                   obj_type->kind == TYPE_OPTION ? "option" : "result", e->field.name);
        return poison(e);
    }

    /* '.' auto-derefs a single pointer level: `p.field` == `(*p).field`.
       Rewrite to EXPR_DEREF_FIELD so codegen and every kind-dispatched pass
       (const/provenance/lvalue analysis) treat it as through-pointer. */
    if (obj_type->kind == TYPE_POINTER) {
        Type *pointee = resolve_type(ctx, obj_type->pointer.pointee);
        if (pointee->kind == TYPE_STRUCT) {
            e->kind = EXPR_DEREF_FIELD;
            return check_pointer_field(ctx, e, obj_type);
        }
    }

    /* Normal struct field access */
    if (obj_type->kind != TYPE_STRUCT) {
        if (obj_type->kind == TYPE_UNION)
            diag_error(e->loc, "a union value has no fields; match '%s' to "
                "reach a variant's payload (the '%s.%s' spelling constructs "
                "a variant, and needs the union's type name)",
                type_name(obj_type), type_name(obj_type), e->field.name);
        else
            diag_error(e->loc, "field access on non-struct type %s", type_name(obj_type));
        return poison(e);
    }
    if (obj_type->struc.is_tuple) {
        diag_error(e->loc, "tuple elements are accessed by index (e.g. t[0]), "
            "not by field name");
        return poison(e);
    }
    Type *ft = resolve_type(ctx, struct_field_type(obj_type, e->field.name));
    if (!ft) {
        diag_error(e->loc, "struct '%s' has no field '%s'",
            type_name(obj_type), e->field.name);
        return poison(e);
    }
    if (ft->kind == TYPE_FIXED_ARRAY) {
        /* Lvalue check: object must have stable storage */
        if (!is_lvalue_expr(e->field.object)) {
            diag_error(e->loc,
                "cannot access inline array field '%s' on a temporary; "
                "bind the struct to a variable first",
                e->field.name);
            return poison(e);
        }
        e->field.fixed_array_type = ft;
        e->type = type_slice(ctx->arena, ft->fixed_array.elem);
        /* A view of an inline array lies in the struct's own memory,
         * so it is read-only where that is: in an immutable binding,
         * or behind a read-only reference. */
        if (readonly_storage_root(e->field.object) ||
            is_write_through_const_type(e->field.object))
            e->type = type_make_const(ctx->arena, e->type);
        /* The view points into the struct's own storage: stack
         * for a local (or by-value parameter), static for a
         * global, the pointee's for a path through a pointer. */
        e->prov = lvalue_storage_prov(e->field.object);
        /* Its elements are the struct's own, so they carry the
         * struct's tag, as a pointer field read out of it does. */
        e->elem_prov = prov_loaded(e->field.object->prov);
    } else {
        e->type = ft;
        /* Propagate provenance from the struct so reading a pointer
           field out of a stack-provenance struct stays tainted. */
        if (type_has_provenance(ft)) {
            inherit_prov(e, e->field.object);
            e->prov = prov_loaded(e->prov);
        }
    }
    return e->type;
}

/* Does a value of type `t` have member `name`: a slice's, option's or
 * result's built-in member, or a struct field, through one pointer level? */
static bool value_has_member(CheckCtx *ctx, Type *t, const char *name) {
    t = resolve_type(ctx, t);
    if (type_builtin_member_type(ctx->arena, t, name)) return true;
    if (t->kind == TYPE_POINTER) t = resolve_type(ctx, t->pointer.pointee);
    if (t->kind != TYPE_STRUCT || t->struc.is_tuple) return false;
    return type_struct_field(t, name) != NULL;
}

/* `x.m` where `x` names a value with no member `m`, while a module, union
 * or enum of the same name has one. Types and modules share names with
 * values, and at '.' a value in scope is read first, so the value hides
 * the other. Report that, in place of the value's no-such-field error. */
static bool report_value_hides_name(CheckCtx *ctx, Expr *e, Type *obj_type) {
    Expr *obj = e->field.object;
    if (obj->kind != EXPR_IDENT || expr_is_type_ref(obj)) return false;
    const char *name = obj->ident.name, *m = e->field.name;
    if (value_has_member(ctx, obj_type, m)) return false;
    const char *what = NULL;
    Symbol *s = resolve_symbol_kind(ctx, name, DECL_MODULE);
    if (s && s->members && symtab_lookup(s->members, m)) what = "module";
    if (!what && (s = resolve_symbol_kind(ctx, name, DECL_UNION)) &&
        type_union_variant(s->type, m))
        what = "union";
    if (!what && (s = resolve_symbol_kind(ctx, name, DECL_ENUM)) &&
        s->type && s->type->kind == TYPE_ENUM && enum_has_member(s->type, m))
        what = "enum";
    if (!what) return false;
    diag_error(e->loc, "'%s' here is a value, which hides %s '%s' of the "
        "same name; rename the value to reach '%s.%s'", name, what, name,
        name, m);
    return true;
}

/* A field access `a.b`: a module member, a member of a type name (variant
 * constructor, enum variant, type property, companion module member), or a
 * value field. */
static Type *check_field(CheckCtx *ctx, Expr *e) {
    /* Static type properties: i32.min, f64.nan, etc. */
    if (e->field.object->kind == EXPR_IDENT) {
        const char *codegen_cstr = NULL;
        Type *prop_type = resolve_type_property(
            e->field.object->ident.name, e->field.name, &codegen_cstr);
        if (prop_type == (Type *)-1) {
            /* Valid type name but unsupported property */
            diag_error(e->loc, "type '%s' has no property '%s'",
                e->field.object->ident.name, e->field.name);
            return poison(e);
        }
        if (prop_type) {
            e->field.codegen_name = codegen_cstr;
            e->field.is_type_property = true;
            e->type = prop_type;
            return e->type;
        }
    }

    /* Type variable property access: 'a.min, 'a.max, etc. The property name
     * is validated here; codegen resolves the concrete value under the
     * instance's substitution (g_subst). */
    if (e->field.object->kind == EXPR_TYPE_VAR_REF) {
        const char *prop = e->field.name;
        const char *tv_name = e->field.object->type_var_ref.name;
        /* A const param is a value, not a type, so it has no properties.
         * Property access is itself type-kind evidence: it pins an
         * as-yet-unknown prefix var to type. */
        if (pin_fn_param_kind(ctx, tv_name, GP_TYPE) == GP_CONST) {
            diag_error(e->loc,
                "const parameter %s is a value, not a type; it has no property '%s'",
                tv_name, prop);
            return poison(e);
        }
        Type *pt = type_property_type(type_type_var(ctx->arena, tv_name), prop);
        if (!pt) {
            diag_error(e->loc, "unknown type property '%s'", prop);
            return poison(e);
        }
        e->type = pt;
        return e->type;
    }

    Type *obj_type = check_operand(ctx, e->field.object);
    if (type_is_error(obj_type)) { return poison(e); }

    /* The module the object denotes, if any (resolved when it was checked;
     * a local binding denotes none), and the member table holding that
     * module, where its companion type is looked up. */
    Symbol *mod_sym = expr_module(e->field.object);
    SymbolTable *mod_owner = NULL;
    if (mod_sym && e->field.object->kind == EXPR_FIELD) {
        Symbol *owner = expr_module(e->field.object->field.object);
        mod_owner = owner ? owner->members : NULL;
    }

    if (mod_sym && mod_sym->members)
        return check_module_member(ctx, e, mod_sym, mod_owner);
    if (!mod_sym && report_value_hides_name(ctx, e, obj_type))
        return poison(e);

    Type *member_type = check_type_name_member(ctx, e, obj_type);
    if (member_type) return member_type;

    return check_value_field(ctx, e, obj_type);
}

/* Check the element count of an alloc or alloca form, named `what` in
 * diagnostics: an integer, and not a negative literal. Any other count is
 * judged when the program runs (alloc_count_risk). */
static bool check_alloc_count(CheckCtx *ctx, Expr *e, const char *what) {
    Expr *count = e->alloc_expr.size_expr;
    Type *t = check_operand(ctx, count);
    if (type_is_error(t)) return false;
    if (!type_is_integer(t)) {
        diag_error(e->loc, "%s must be integer, got %s", what, type_name(t));
        return false;
    }
    int64_t v;
    if (type_is_signed(t) && length_literal_value(count, &v) && v < 0) {
        diag_error(count->loc, "%s cannot be negative, got %lld", what, (long long)v);
        return false;
    }
    return true;
}

/* alloca(...): a dynamic-stack buffer alloca(T[n]) or alloca(T[] { len = n }), or a
 * stack copy of an interpolated string or slice literal. */
static Type *check_alloca(CheckCtx *ctx, Expr *e) {
    /* alloca(...): dynamic stack. Same shapes as alloc, but the result is
     * the value directly (no option, no failure sentinel) and is tagged
     * PROV_STACK, so escape analysis forbids returning it or storing it in
     * heap or static memory, like any stack temporary. */
    if (e->alloc_expr.alloc_type) {
        Type *ty = resolve_type(ctx, e->alloc_expr.alloc_type);
        e->alloc_expr.alloc_type = ty;
        if (e->alloc_expr.size_expr) {
            if (!check_alloc_count(ctx, e, e->alloc_expr.alloc_raw
                                   ? "alloca buffer size" : "alloca slice length"))
                return poison(e);
            e->type = e->alloc_expr.alloc_raw
                ? type_pointer(ctx->arena, ty)   /* alloca(T[n]): T* */
                : type_slice(ctx->arena, ty);    /* alloca(T[] { len = n }): T[] */
        } else {
            /* alloca(T): a fixed-size stack object, which is what an
             * ordinary local binding already is. alloca exists to make
             * runtime-sized stack allocation explicit (spec: Dynamic stack
             * (alloca)), so the sizeless form is not one of its shapes.
             * Every spelling of it is rejected here: alloca(i32),
             * alloca(m.point), alloca('a), alloca(point). */
            diag_error(e->loc,
                "alloca(%s) has no runtime size; use a plain let binding "
                "for a fixed-size local, or alloca(T[n]) / "
                "alloca(T[] { len = n }) for a runtime-sized buffer", type_name(ty));
            return poison(e);
        }
        e->prov = prov_stack_at(ctx->scope->loop_level);
        return e->type;
    }
    /* alloca(expr): only an interpolated string or a slice literal makes
     * sense as a runtime-sized stack temporary. */
    Expr *ie = e->alloc_expr.init_expr;
    Type *t = check_expr(ctx, ie);
    if (type_is_error(t)) { return poison(e); }
    if (ie->kind == EXPR_FUNC || t->kind == TYPE_FUNC) {
        diag_error(e->loc, "alloca of a closure is meaningless: a capturing "
            "closure's context is already stack-allocated; use alloc(...) to "
            "promote it to the heap");
        return poison(e);
    }
    /* Only these two build fresh stack storage, which is what makes
     * the result writable. Codegen emits no copy for any other operand, so
     * accepting one would return an alias to the operand's own storage
     * with its const dropped (`alloca(s)` of a string literal would be a
     * writable str pointing into .rodata). */
    if (ie->kind == EXPR_INTERP_STRING || ie->kind == EXPR_ARRAY_LIT) {
        e->type = fresh_copy_type(ctx->arena, t);
        e->prov = prov_stack_at(ctx->scope->loop_level);
        return e->type;
    }
    diag_error(e->loc,
        "alloca(expr) requires an interpolated string or a slice literal; "
        "any other operand would be "
        "aliased rather than copied; use alloca(T[n]) or "
        "alloca(T[] { len = n }) for a zeroed buffer");
    return poison(e);
}

/* Whether `ie` is a scalar literal: a number, a character or a bool, negated
 * or not. */
static bool is_scalar_literal(Expr *ie) {
    if (ie->kind == EXPR_UNARY_PREFIX && ie->unary_prefix.op == TOK_MINUS)
        ie = ie->unary_prefix.operand;
    return ie->kind == EXPR_INT_LIT || ie->kind == EXPR_FLOAT_LIT ||
           ie->kind == EXPR_BOOL_LIT || ie->kind == EXPR_CHAR_LIT;
}

/* Report an alloc operand that is a value rather than a type or a composite
 * literal, pointing at what puts that value on the heap. */
static void report_alloc_value(Expr *e, Expr *ie, Type *t) {
    const char *tn = type_name(t);
    if (t->kind == TYPE_VOID || t->kind == TYPE_NEVER) {
        diag_error(e->loc, "alloc's operand is a type or a literal, and this "
            "expression has type %s", tn);
    } else if (ie->kind == EXPR_DEFAULT) {
        diag_error(e->loc, "alloc's operand is a type or a literal, and this is "
            "the zero value of %s; alloc(%s) is already zeroed storage", tn, tn);
    } else if (is_scalar_literal(ie)) {
        /* alloc(256) would read as C's malloc(256). */
        diag_error(e->loc, "alloc's operand is a type or a composite literal, and "
            "this is a scalar literal of type %s; for a heap %s write alloc(%s) "
            "and store the value through the pointer%s", tn, tn, tn,
            type_is_integer(t) ? "; for a buffer of n elements write alloc(T[n]) "
                                 "or alloc(T[] { len = n })" : "");
    } else if (ie->kind == EXPR_SLICE_LIT) {
        diag_error(e->loc, "alloc's operand is a type or a literal, and a view "
            "literal makes no storage of its own; to copy the elements it refers "
            "to, bind it with let and write alloc_copy(name)");
    } else if (is_cstr_type(t)) {
        diag_error(e->loc, "alloc's operand is a type or a literal, and this is "
            "a value of type %s; a cstr has no length to copy by, so build a "
            "heap copy with alloc(c\"%%s{s}\")!", tn);
    } else if (is_pointer_value(t)) {
        diag_error(e->loc, "alloc's operand is a type or a literal, and this is "
            "a value of type %s; to copy what it points at, write alloc_copy(*p)%s",
            tn, t->kind == TYPE_OPTION ? " on the unwrapped pointer" : "");
    } else if (t->kind == TYPE_TYPE_VAR) {
        diag_error(e->loc, "alloc's operand is a type or a literal, and this is "
            "a value of type %s; write alloc(%s) and store the value through the "
            "pointer", tn, tn);
    } else if (ie->kind == EXPR_IDENT) {
        diag_error(e->loc, "alloc's operand is a type or a literal, and '%s' is "
            "a value of type %s; to copy it to the heap write alloc_copy(%s)",
            ie->ident.name, tn, ie->ident.name);
    } else {
        diag_error(e->loc, "alloc's operand is a type or a literal, and this is "
            "a value of type %s; to copy it to the heap write alloc_copy(...)", tn);
    }
}

/* Whether alloc may build `ie` in new heap storage: a composite literal,
 * which spells or implies its type and is written straight into the
 * allocation. A scalar literal does not qualify (it does not spell its type,
 * and alloc(256) would read as malloc(256)), nor does `none(T)`, whose zeroed
 * storage is alloc(T?). */
static bool alloc_builds(Expr *ie) {
    switch (ie->kind) {
    case EXPR_STRUCT_LIT: case EXPR_TUPLE_LIT: case EXPR_ARRAY_LIT:
    case EXPR_STRING_LIT: case EXPR_CSTRING_LIT: case EXPR_INTERP_STRING:
    case EXPR_FUNC: case EXPR_SOME: case EXPR_OK: case EXPR_ERR:
        return true;
    case EXPR_CALL:
        /* A union constructor with a payload: u.v(x) */
        return ie->call.func->kind == EXPR_FIELD &&
               ie->call.func->field.is_variant_constructor &&
               ie->type && ie->type->kind == TYPE_UNION;
    case EXPR_FIELD:
        /* A payload-less union variant: u.v */
        return ie->field.is_variant_constructor &&
               ie->type && ie->type->kind == TYPE_UNION;
    default:
        return false;
    }
}

/* Report an alloc_copy operand written as a literal. A literal is not a value
 * that exists until something makes it, so there is nothing to copy: alloc
 * builds the composite ones in place, and each has that one spelling. */
static void report_alloc_copy_literal(Expr *e, Expr *ie, Type *t) {
    const char *tn = type_name(t);
    if (ie->kind == EXPR_DEFAULT)
        diag_error(e->loc, "alloc_copy copies a value that already exists, and "
            "this is the zero value of %s; alloc(%s) is already zeroed storage",
            tn, tn);
    else if (is_scalar_literal(ie))
        diag_error(e->loc, "alloc_copy copies a value that already exists, and "
            "this is a scalar literal of type %s; for a heap %s write alloc(%s) "
            "and store the value through the pointer", tn, tn, tn);
    else if (ie->kind == EXPR_SLICE_LIT)
        diag_error(e->loc, "alloc_copy copies a value that already exists, and "
            "this is a view literal; bind it with let and write alloc_copy(name)");
    else
        diag_error(e->loc, "alloc_copy copies a value that already exists, and "
            "this is a literal; build it with alloc(...) instead");
}

/* A heap closure from a lambda whose context layout is in view: alloc of the
 * lambda literal builds its context on the heap, and alloc_copy of the let
 * bound directly to one copies that closure's context there. Either way the
 * closure may outlive its creator (returnable, storable in heap structs), and
 * free(f) releases it. A function value's fat pointer carries no context
 * size, so no other function value can be copied. */
static Type *alloc_closure(CheckCtx *ctx, Expr *e, Expr *ie, Type *t) {
    Expr *lam = ie->kind == EXPR_FUNC ? ie
        : ie->kind == EXPR_IDENT ? scope_lookup_lambda_init(ctx->scope, ie->ident.name)
        : NULL;
    if (!lam) {
        diag_error(e->loc, "alloc_copy of a function value requires an immutable "
            "let bound directly to a capturing lambda; any other function "
            "value's context layout is unknown here");
        return poison(e);
    }
    if (lam->func.capture_count == 0) {
        diag_error(e->loc, "closure captures nothing; a non-capturing function "
            "has no lifetime restriction and needs no heap allocation");
        return poison(e);
    }
    if (reject_stack_captures(e, lam)) { return poison(e); }
    if (lam == ie) ie->func.heap_alloc = true;
    else e->alloc_expr.closure_src = lam;
    e->type = type_option(ctx->arena, t);
    e->prov = PROV_HEAP;
    return e->type;
}

/* The elements of a slice or string copied to the heap: T[]?, str?. The copy
 * is one level deep: the elements are copied as they are, so stack-derived
 * element values would be stored in heap memory, the store a heap struct's
 * fields are judged by. The copy is new storage, so it is writable. */
static Type *alloc_slice_copy(CheckCtx *ctx, Expr *e, Expr *ie, Type *t) {
    if (prov_is_stack(ie->elem_prov) && type_has_provenance(t->slice.elem)) {
        diag_error(ie->loc,
            "cannot heap-copy a slice of stack-allocated %s; the copy "
            "duplicates the elements, not what they point to",
            type_name(t->slice.elem));
    }
    e->type = type_option(ctx->arena, fresh_copy_type(ctx->arena, t));
    e->prov = PROV_HEAP;
    e->elem_prov = ie->elem_prov;
    return e->type;
}

/* A value stored into a new heap object: T*?. The copy is one level deep, so
 * whatever the value holds must outlive the frame. A struct literal is judged
 * field by field and a union constructor by its payload, where the location is
 * exact. The value keeps its type: an option of a read-only view stays one. */
static Type *alloc_box_value(CheckCtx *ctx, Expr *e, Expr *ie, Type *t) {
    if (ie->kind == EXPR_STRUCT_LIT) {
        for (int i = 0; i < ie->struct_lit.field_count; i++) {
            FieldInit *fi = &ie->struct_lit.fields[i];
            ProvPair c;
            Type *carrier;
            if (field_init_prov(struct_field_type(ie->type, fi->name), fi->value, &c, &carrier) &&
                prov_is_stack(c.prov))
                diag_error(fi->value->loc,
                    "cannot store stack-allocated %s in heap-allocated struct",
                    type_name(carrier));
        }
    } else if (t->kind == TYPE_UNION && prov_is_stack(ie->prov)) {
        /* A union constructor tags itself PROV_STACK when its payload is
         * stack-derived, and a union variable carries what it was built
         * from. */
        Expr *payload = (ie->kind == EXPR_CALL && ie->call.arg_count > 0)
            ? ie->call.args[0] : ie;
        diag_error(payload->loc,
            "cannot store stack-allocated %s in heap-allocated union",
            type_name(payload->type));
    } else if (prov_is_stack(ie->prov) && type_has_provenance(t)) {
        diag_error(ie->loc, "cannot store stack-allocated %s in heap memory",
                   type_name(t));
    }
    e->alloc_expr.box = true;
    e->type = type_option(ctx->arena, type_pointer(ctx->arena, t));
    e->prov = PROV_HEAP;
    /* The box holds what the value held, with the same provenance. */
    e->elem_prov = prov_is_given(ie->prov) ? merge_prov(ie->elem_prov, ie->prov) : ie->elem_prov;
    return e->type;
}

/* alloc_copy(v): a value that already exists, copied to the heap and referred
 * to as alloc refers to a literal of its type. A slice or string keeps its
 * type with its elements copied, a closure keeps its type with its context
 * copied, and any other value is copied into a new heap object, T*?. A
 * pointer does not say how many values it points at, and a value of a type
 * variable's type would be copied one way or the other by instance, so
 * neither has a copy. */
static Type *check_alloc_copy(CheckCtx *ctx, Expr *e) {
    Expr *ie = e->alloc_expr.init_expr;
    Type *t = check_operand(ctx, ie);
    if (type_is_error(t)) { return poison(e); }
    const char *tn = type_name(t);
    if (t->kind == TYPE_VOID || t->kind == TYPE_NEVER) {
        diag_error(e->loc, "alloc_copy copies a value, and this expression has "
            "type %s", tn);
        return poison(e);
    }
    if (alloc_builds(ie) || is_scalar_literal(ie) || ie->kind == EXPR_SLICE_LIT ||
        ie->kind == EXPR_DEFAULT) {
        report_alloc_copy_literal(e, ie, t);
        return poison(e);
    }
    if (is_cstr_type(t)) {
        diag_error(e->loc, "alloc_copy of a value of type %s: a cstr has no "
            "length to copy by; build a heap copy with alloc(c\"%%s{s}\")!", tn);
        return poison(e);
    }
    if (is_pointer_value(t)) {
        diag_error(e->loc, "alloc_copy of a value of type %s: a pointer does not "
            "say how many values it points at; copy the one it points at with "
            "alloc_copy(*p)%s", tn,
            t->kind == TYPE_OPTION ? " on the unwrapped pointer" : "");
        return poison(e);
    }
    if (t->kind == TYPE_TYPE_VAR) {
        diag_error(e->loc, "alloc_copy of a value of type %s: a slice instance "
            "would copy its elements and any other would be stored in a new heap "
            "object, so generic code writes alloc(%s) and stores the value "
            "through the pointer", tn, tn);
        return poison(e);
    }
    if (t->kind == TYPE_FUNC) return alloc_closure(ctx, e, ie, t);
    if (t->kind == TYPE_SLICE) return alloc_slice_copy(ctx, e, ie, t);
    return alloc_box_value(ctx, e, ie, t);
}

/* alloc(X) where X was not written as a type: a name, which alloc reads as a
 * type (as size_of and default do), or a composite literal to build in the
 * new storage. Sets e->type, or poisons it after reporting. */
static Type *check_alloc_build(CheckCtx *ctx, Expr *e) {
    Expr *ie = e->alloc_expr.init_expr;
    if (ie->kind == EXPR_IDENT) {
        const char *name = ie->ident.name;
        Symbol *as_type = resolve_symbol_kind(ctx, name, DECL_STRUCT);
        if (!as_type) as_type = resolve_symbol_kind(ctx, name, DECL_UNION);
        if (!as_type) as_type = resolve_symbol_kind(ctx, name, DECL_ENUM);
        bool is_value = scope_lookup_capture(ctx->scope, name,
            NULL, NULL, NULL, NULL, NULL, NULL) != NULL ||
            resolve_symbol_kind(ctx, name, DECL_LET) != NULL;
        if (!as_type && is_value) {
            Type *t = check_operand(ctx, ie);
            if (!type_is_error(t)) report_alloc_value(e, ie, t);
            return poison(e);
        }
        Type *stub = arena_alloc(ctx->arena, sizeof(Type));
        stub->kind = TYPE_STUB;
        stub->stub.name = name;
        SrcLoc saved = ctx->type_loc;
        ctx->type_loc = ie->loc;
        Type *ty = resolve_type(ctx, stub);
        ctx->type_loc = saved;
        if (type_is_error(ty) || ty == stub) { return poison(e); }
        e->alloc_expr.alloc_type = ty;
        e->alloc_expr.init_expr = NULL;
        e->type = type_option(ctx->arena, type_pointer(ctx->arena, ty));
        e->prov = PROV_HEAP;
        return e->type;
    }
    Type *t = check_operand(ctx, ie);
    if (type_is_error(t)) { return poison(e); }
    if (!alloc_builds(ie)) {
        report_alloc_value(e, ie, t);
        return poison(e);
    }
    if (ie->kind == EXPR_FUNC) return alloc_closure(ctx, e, ie, t);
    /* A cstr literal, interpolation or (cstr) conversion: cstr?, its bytes
     * and NUL written to new, writable heap storage. */
    if (is_cstr_type(t)) {
        e->type = type_option(ctx->arena, type_pointer(ctx->arena, type_uint8()));
        e->prov = PROV_HEAP;
        return e->type;
    }
    if (t->kind == TYPE_SLICE) return alloc_slice_copy(ctx, e, ie, t);
    return alloc_box_value(ctx, e, ie, t);
}

/* The brackets of alloc(T[n]) hold a count when T names a type. Report a name
 * that is only a value, an element `xs[i]` of which the parser reads the same
 * way. Returns whether it did. */
static bool report_alloc_of_element(CheckCtx *ctx, Expr *e) {
    Type *t = e->alloc_expr.alloc_type;
    if (t->kind != TYPE_STUB || t->stub.type_arg_count > 0) return false;
    const char *name = t->stub.name;
    const char *dot = strchr(name, '.');
    const char *root = dot ? intern(ctx->intern, name, (int)(dot - name)) : name;
    Symbol *sym = dot ? resolve_dotted_name(ctx, name) : NULL;
    if (dot ? sym && sym->kind != DECL_LET
            : resolve_symbol_kind(ctx, name, DECL_STRUCT) ||
              resolve_symbol_kind(ctx, name, DECL_UNION) ||
              resolve_symbol_kind(ctx, name, DECL_ENUM))
        return false;
    if (!sym && !scope_lookup_capture(ctx->scope, root, NULL, NULL, NULL, NULL, NULL, NULL) &&
        !resolve_symbol_kind(ctx, root, DECL_LET))
        return false;
    const char *op = e->alloc_expr.is_stack ? "alloca" : "alloc";
    diag_error(e->loc, "%s(T[n]) takes a type and a count, and '%s' is a value; "
        "to copy its element to the heap write alloc_copy(%s[...])", op, name, name);
    return true;
}

/* The built-in `allocator` type, or NULL in a program that never names it. */
static Type *allocator_type(CheckCtx *ctx) {
    Symbol *sym = global_lookup_kind(ctx->symtab, intern_cstr(ctx->intern, "allocator"),
                                     DECL_STRUCT, NULL);
    return sym ? sym->type : NULL;
}

/* Check the allocator operand of alloc, alloc_copy or free, `op`. */
static bool check_allocator(CheckCtx *ctx, Expr *mem, const char *op) {
    Type *t = check_operand(ctx, mem);
    if (type_is_error(t)) return false;
    if (expr_is_type_ref(mem)) {
        diag_error(mem->loc, "'%s' is a type, not a value", type_name(t));
        return false;
    }
    Type *al = allocator_type(ctx);
    if (al && type_eq(t, al)) return true;
    diag_error(mem->loc, "%s's second operand is an allocator, got %s%s", op, type_name(t),
               type_is_integer(t) && strcmp(op, "alloc") == 0
                   ? "; a buffer of n elements is alloc(T[n])" : "");
    return false;
}

static Type *check_alloc_operand(CheckCtx *ctx, Expr *e);

/* alloc(...), alloca(...) and alloc_copy(...). */
static Type *check_alloc(CheckCtx *ctx, Expr *e) {
    Expr *mem = e->alloc_expr.allocator;
    bool ok = !mem || check_allocator(ctx, mem, e->alloc_expr.copy ? "alloc_copy" : "alloc");
    Type *t = check_alloc_operand(ctx, e);
    if (!ok) return poison(e);
    if (custom_allocator(mem) && e->prov == PROV_HEAP) e->prov = PROV_ALLOCATOR;
    return t;
}

/* The operand that says what to allocate. */
static Type *check_alloc_operand(CheckCtx *ctx, Expr *e) {
    if (e->alloc_expr.copy) return check_alloc_copy(ctx, e);
    /* A module-qualified name in the operand slot (alloc(shapes.point) vs
     * alloc(cfg.origin)) is a type or a value depending on what the name
     * denotes, which only name resolution can answer. The parser hands
     * every `)`-terminated dotted operand here as an expression; settle it
     * once, before the stack/heap split, so both operators share the
     * judgment. The operand is a type position, so a local that shares the
     * module's name does not hide the module here. resolve_dotted_name
     * reports nothing, so a value name stays an expression, which is
     * reported below as a value. */
    if (!e->alloc_expr.alloc_type && e->alloc_expr.init_expr &&
        e->alloc_expr.init_expr->kind == EXPR_FIELD) {
        const char *dotted = expr_dotted_name(ctx, e->alloc_expr.init_expr);
        Symbol *sym = dotted ? resolve_dotted_name(ctx, dotted) : NULL;
        bool names_type = sym && (sym->kind == DECL_STRUCT ||
            sym->kind == DECL_UNION || sym->kind == DECL_ENUM);
        if (names_type) {
            Type *stub = arena_alloc(ctx->arena, sizeof(Type));
            stub->kind = TYPE_STUB;
            stub->stub.name = intern_cstr(ctx->intern, dotted);
            SrcLoc saved = ctx->type_loc;
            ctx->type_loc = e->alloc_expr.init_expr->loc;
            Type *ty = resolve_type(ctx, stub);
            ctx->type_loc = saved;
            if (type_is_error(ty)) return poison(e);
            if (ty != stub) {
                e->alloc_expr.alloc_type = ty;
                e->alloc_expr.init_expr = NULL;
            }
        }
    }
    if (e->alloc_expr.alloc_raw && report_alloc_of_element(ctx, e))
        return poison(e);
    if (e->alloc_expr.is_stack)
        return check_alloca(ctx, e);
    if (e->alloc_expr.alloc_type) {
        Type *ty = resolve_type(ctx, e->alloc_expr.alloc_type);
        e->alloc_expr.alloc_type = ty;

        if (e->alloc_expr.size_expr && e->alloc_expr.alloc_raw) {
            /* alloc(T[n]): T*? (raw buffer) */
            if (!check_alloc_count(ctx, e, "alloc buffer size")) return poison(e);
            e->type = type_option(ctx->arena, type_pointer(ctx->arena, ty));
            e->prov = PROV_HEAP;
        } else if (e->alloc_expr.size_expr) {
            /* alloc(T[] { len = n }): T[]? */
            if (!check_alloc_count(ctx, e, "alloc slice length")) return poison(e);
            e->type = type_option(ctx->arena, type_slice(ctx->arena, ty));
            e->prov = PROV_HEAP;
        } else {
            /* alloc(T): T*? */
            e->type = type_option(ctx->arena, type_pointer(ctx->arena, ty));
            e->prov = PROV_HEAP;
        }
        return e->type;
    }
    return check_alloc_build(ctx, e);
}

/* Check each `?` in a function body against the function's return type
 * `ret`. A body containing x? can exit early with the failure (err(code) or
 * none), so the return type must already be the matching carrier at its top
 * layer (a result for result propagation, an option for option
 * propagation), anchored like every FC return type by what the success
 * paths explicitly construct (ok(...)/err(...)/some(...)/none(T), bare `ok`
 * for void!). The `?` contributes nothing to inference: lifting T to T!/T?
 * would write a return type the source never spells (spec: Propagation:
 * `x?`). Propagation never converts: err's code is i32 on both sides and
 * none carries nothing, so any T!'s failure propagates unchanged through
 * any U!-returning function. */
static void check_propagations(LambdaCtx *lc, Type *ret) {
    for (int i = 0; i < lc->prop_count; i++) {
        Expr *pe = lc->props[i];
        Type *pt = pe->unary_postfix.operand->type;
        if (pt && pt->kind == TYPE_RESULT && ret->kind != TYPE_RESULT) {
            diag_error(pe->loc,
                "result propagation (?) requires the enclosing function "
                "to return a result type, but it returns %s; construct "
                "the result explicitly on the success paths: "
                "ok(...)/err(...), or a bare 'ok' for void!",
                type_name(ret));
        } else if (pt && pt->kind == TYPE_OPTION &&
                   ret->kind != TYPE_OPTION) {
            diag_error(pe->loc,
                "option propagation (?) requires the enclosing function "
                "to return an option type, but it returns %s; construct "
                "the option explicitly on the success paths: "
                "some(...)/none(T)",
                type_name(ret));
        }
        /* Stamp the resolved return type; codegen builds the
           early-return failure value at this type. */
        pe->unary_postfix.prop_fn_ret = ret;
    }
}

/* A valued `return` against its function's return type `ret`. */
static void check_return_value(Expr *re, Type *ret) {
    Type *vt = re->return_expr.value->type;
    if (!vt || type_is_error(vt) || type_is_error(ret)) return;
    if (!type_eq(vt, ret))
        diag_error(re->loc, "return type mismatch: expected %s, got %s",
                   type_name(ret), type_name(vt));
}

/* A bare `return` against its function's return type `ret`. */
static void check_bare_return(Expr *re, Type *ret) {
    if (ret->kind != TYPE_VOID && !type_is_error(ret))
        diag_error(re->loc, "return type mismatch: expected %s, got void",
                   type_name(ret));
}

/* Validate every explicit `return [value]` against the inferred return type.
 * A bare `return` requires a void-returning function; `return value` requires
 * strict type equality with the inferred return type. There is no widening:
 * `return` joins the body's tail expression as a symmetric contributor to the
 * inferred return type, the rule used for `if`/`else` branches, `match` arms
 * and `loop break` values (spec: Implicit Widening). Widening takes an
 * explicit cast: `return (i64) x`. */
static void check_returns(LambdaCtx *lc, Type *ret) {
    for (int i = 0; i < lc->return_count; i++) {
        Expr *re = lc->returns[i];
        if (re->return_expr.value) check_return_value(re, ret);
        else check_bare_return(re, ret);
    }
}

/* ---- Sequences ----
 *
 * A function whose body has a `yield` is a sequence function: calling it runs
 * nothing and makes a seq<T> (declared in allocator.fc), and `for` over that
 * runs the body, which hands each element to the loop's body. All of it is
 * rewritten here as functions and calls, so no backend knows of it:
 *
 *   let f = (p: P) ->     let f = (p: P, k: (T) -> bool) ->
 *       yield v               if !k(v) then return false
 *       yield_all f(q)        if !f(q, k) then return false
 *       return                return true
 *                             true
 *
 *   f(a)                  { let a0 = a; seq { run = (k: (T) -> bool) -> f(a0, k) } }
 *
 *   for x in f(a) do      let mut left = false
 *       if p(x) then break        let mut result = default(R)
 *       if q(x) then return y     f(a, (x: T) ->
 *       body                          if p(x) then return false
 *                                     if q(x) then { result = y; left = true; return false }
 *                                     body; true)
 *                                 if left then return result
 *
 * `left` tells a `return` from a `break`. A loop with no `break` of its own needs
 * no such question: it is `if !f(a, ...) then return result`. And `result` is left
 * out of a sequence function whose loops only ever return false, for a stop.
 *
 * So a seq holds its arguments in the frame that made the call, and has the
 * lifetime of a closure made there. A loop or yield_all directly over a call of
 * a sequence function makes no seq: it calls the function (CheckCtx.seq_direct).
 *
 * T is found first, by checking a copy of the body as recursive return types
 * are, since the consumer's type needs it. R is the enclosing function's return
 * type, which is known only once its body is checked: until then it is a cell
 * the rewritten code refers to (LambdaCtx.exit_type, settle_seq_exits). */

/* The names the rewritten code binds. No source name has a space. */
#define SEQ_CONSUMER " consumer"
#define SEQ_LEFT     " left"
#define SEQ_RESULT   " result"
#define SEQ_COUNT    " count"
#define SEQ_ELEM     " elem"
#define SEQ_VALUE    " value"

static Type *check_func(CheckCtx *ctx, Expr *e);
static Type *check_ident(CheckCtx *ctx, Expr *e);
static Type *check_for(CheckCtx *ctx, Expr *e);

/* The element type of a seq<T>, or NULL for any other type. */
static Type *seq_elem(const Type *t) {
    if (!t || t->kind != TYPE_STRUCT || t->struc.type_arg_count != 1) return NULL;
    const Symbol *s = t->struc.resolved_sym;
    return s && s->decl && is_builtin_file(s->decl->loc.filename) ? t->struc.type_args[0] : NULL;
}

static Type *seq_of(CheckCtx *ctx, Type *elem) {
    Type *t = arena_alloc(ctx->arena, sizeof(Type));
    t->kind = TYPE_STUB;
    t->stub.name = intern_cstr(ctx->intern, "seq");
    t->stub.type_args = arena_dup(ctx->arena, &elem, 1, sizeof(Type *));
    t->stub.type_arg_count = 1;
    return resolve_type(ctx, t);
}

/* What a sequence function hands its elements to: (elem) -> bool. */
static Type *seq_consumer_type(CheckCtx *ctx, Type *elem) {
    Type *t = arena_alloc(ctx->arena, sizeof(Type));
    t->kind = TYPE_FUNC;
    t->func.param_types = arena_dup(ctx->arena, &elem, 1, sizeof(Type *));
    t->func.param_count = 1;
    t->func.return_type = type_bool();
    return t;
}

/* The type of the function emitted for a sequence function of type `ft`. */
static Type *seq_run_type(CheckCtx *ctx, const Type *ft) {
    Type *elem = seq_elem(ft->func.return_type);
    Type *t = arena_dup(ctx->arena, ft, 1, sizeof *ft);
    int n = ft->func.param_count;
    t->func.param_types = arena_alloc(ctx->arena, sizeof(Type *) * (size_t)(n + 1));
    if (n) memcpy(t->func.param_types, ft->func.param_types, sizeof(Type *) * (size_t)n);
    t->func.param_types[n] = seq_consumer_type(ctx, elem ? elem : type_error());
    t->func.param_count = n + 1;
    t->func.return_type = type_bool();
    return t;
}

/* The function whose code a loop body over a sequence belongs to. */
static LambdaCtx *owner_fn(LambdaCtx *lc) {
    while (lc && lc->for_body) lc = lc->parent;
    return lc;
}

static Expr *seq_node(CheckCtx *ctx, ExprKind kind, SrcLoc loc) {
    Expr *e = arena_alloc(ctx->arena, sizeof(Expr));
    e->kind = kind;
    e->loc = loc;
    return e;
}

/* A node made with its type, which no check goes over again. */
static Expr *seq_typed(CheckCtx *ctx, ExprKind kind, SrcLoc loc, Type *type) {
    Expr *e = seq_node(ctx, kind, loc);
    e->type = type;
    e->checked = true;
    return e;
}

static Expr *seq_name(CheckCtx *ctx, const char *name, SrcLoc loc) {
    Expr *e = seq_node(ctx, EXPR_IDENT, loc);
    e->ident.name = intern_cstr(ctx->intern, name);
    return e;
}

/* A use of a name in scope, checked, so that a closure captures it. */
static Expr *seq_use(CheckCtx *ctx, const char *name, SrcLoc loc) {
    Expr *e = seq_name(ctx, name, loc);
    check_ident(ctx, e);
    e->checked = true;
    return e;
}

static Expr *seq_bool(CheckCtx *ctx, bool v, SrcLoc loc) {
    Expr *e = seq_typed(ctx, EXPR_BOOL_LIT, loc, type_bool());
    e->bool_lit.value = v;
    return e;
}

/* `let [mut] name = init`, with init checked, and the name in scope. */
static Expr *seq_let(CheckCtx *ctx, const char *name, Expr *init, bool is_mut) {
    Expr *e = seq_typed(ctx, EXPR_LET, init->loc, type_void());
    name = intern_cstr(ctx->intern, name);
    e->let_expr.let_name = name;
    e->let_expr.codegen_name = local_c_name(ctx->arena, name);
    e->let_expr.let_is_mut = is_mut;
    e->let_expr.made_up = true;
    e->let_expr.let_init = init;
    e->let_expr.let_type = init->type;
    LocalBinding *b = scope_add(ctx->scope, name, e->let_expr.codegen_name, init->type,
                                is_mut, (SrcLoc){0});
    b->prov = init->prov;
    b->elem_prov = init->elem_prov;
    return e;
}

static Expr *seq_assign(CheckCtx *ctx, Expr *target, Expr *value) {
    Expr *e = seq_typed(ctx, EXPR_ASSIGN, value->loc, type_void());
    e->assign.target = target;
    e->assign.value = value;
    return e;
}

/* Make `e` a block of `stmts`, of the type `type`. */
static Type *become_block(CheckCtx *ctx, Expr *e, Expr **stmts, int count, Type *type) {
    memset(&e->block, 0, sizeof e->block);
    e->kind = EXPR_BLOCK;
    e->block.stmts = arena_dup(ctx->arena, stmts, count, sizeof(Expr *));
    e->block.count = count;
    e->type = type;
    e->checked = true;
    return type;
}

/* Make `e` leave the C function it is in with the bool `v`. */
static Type *become_return(CheckCtx *ctx, Expr *e, bool v) {
    Expr *value = seq_bool(ctx, v, e->loc);
    memset(&e->return_expr, 0, sizeof e->return_expr);
    e->kind = EXPR_RETURN;
    e->return_expr.value = value;
    e->type = type_never();
    e->checked = true;
    return e->type;
}

/* Make `e` leave the function the source is in, with the checked value `v`, or
 * none. In a loop body over a sequence, that is to leave the value where the
 * function finds it and stop the sequence. */
static Type *become_leave(CheckCtx *ctx, Expr *e, Expr *v) {
    SrcLoc loc = e->loc;
    if (!ctx->lambda_ctx->for_body) {
        memset(&e->return_expr, 0, sizeof e->return_expr);
        e->kind = EXPR_RETURN;
        e->return_expr.value = v;
        e->type = type_never();
        e->checked = true;
        return e->type;
    }
    Expr *stmts[3];
    int n = 0;
    LambdaCtx *owner = owner_fn(ctx->lambda_ctx);
    bool breaks = false;
    for (LambdaCtx *lc = ctx->lambda_ctx; lc != owner; lc = lc->parent)
        breaks = breaks || lc->fn->func.for_breaks;
    if (v && v->type->kind == TYPE_VOID) {
        stmts[n++] = v;
    } else if (v && !(owner->is_seq && v->kind == EXPR_BOOL_LIT && !v->bool_lit.value)) {
        stmts[n++] = seq_assign(ctx, seq_use(ctx, SEQ_RESULT, loc), v);
        owner->result_used = true;
    }
    if (breaks) {
        stmts[n++] = seq_assign(ctx, seq_use(ctx, SEQ_LEFT, loc), seq_bool(ctx, true, loc));
        owner->left_used = true;
    }
    stmts[n] = seq_node(ctx, EXPR_RETURN, loc);
    become_return(ctx, stmts[n++], false);
    return become_block(ctx, e, stmts, n, type_never());
}

/* `return` in a sequence function, or in a loop body over a sequence. */
static Type *check_seq_return(CheckCtx *ctx, Expr *e) {
    LambdaCtx *owner = owner_fn(ctx->lambda_ctx);
    Expr *v = e->return_expr.value;
    if (e->return_expr.fails) {
        /* The failure of x?, whose type is the function's (settle_seq_exits). */
        if (v->kind == EXPR_ERR) check_expr(ctx, v->err_expr.code);
        v->type = owner->exit_type;
        v->checked = true;
        struct SeqPatch *f = arena_alloc(ctx->arena, sizeof *f);
        *f = (struct SeqPatch){ owner->seq_fails, v, NULL };
        owner->seq_fails = f;
        return become_leave(ctx, e, v);
    }
    if (owner->is_seq) {
        if (v) {
            check_expr(ctx, v);
            diag_error(e->loc, "a sequence function returns no value of its own: hand "
                "elements over with 'yield', and end the sequence with a bare 'return'");
        }
        return become_leave(ctx, e, seq_bool(ctx, true, e->loc));
    }
    if (v) {
        check_expr(ctx, v);
        check_returned_value(ctx, owner->fn, v, e->loc);
        v->checked = true;
    }
    Expr *copy = seq_typed(ctx, EXPR_RETURN, e->loc, type_never());
    copy->return_expr.value = v;
    DA_APPEND(owner->returns, owner->return_count, owner->return_cap, copy);
    if (v && (type_is_never(v->type) || type_is_error(v->type)))
        return become_block(ctx, e, &v, 1, type_never());
    return become_leave(ctx, e, v);
}

static Expr *seq_not(CheckCtx *ctx, Expr *v) {
    Expr *e = seq_typed(ctx, EXPR_UNARY_PREFIX, v->loc, type_bool());
    e->unary_prefix.op = TOK_BANG;
    e->unary_prefix.operand = v;
    return e;
}

/* Make `e` run `run`, which yields false when the consumer has had enough, and
 * then leave the sequence function. */
static Type *become_step(CheckCtx *ctx, Expr *e, Expr *run) {
    SrcLoc loc = e->loc;
    Expr *stop = seq_node(ctx, EXPR_RETURN, loc);
    become_leave(ctx, stop, seq_bool(ctx, false, loc));
    Expr *no = seq_not(ctx, run);
    memset(&e->if_expr, 0, sizeof e->if_expr);
    e->kind = EXPR_IF;
    e->if_expr.cond = no;
    e->if_expr.then_body = stop;
    e->type = type_void();
    e->checked = true;
    return e->type;
}

static void check_yielded_type(LambdaCtx *owner, SrcLoc loc, Type *t) {
    if (!type_is_error(t) && !type_is_error(owner->elem) && !type_eq(t, owner->elem))
        diag_error(loc, "yield type mismatch: the sequence yields %s, got %s",
                   type_name(owner->elem), type_name(t));
}

/* ---- What an element points into ----
 * A sequence's frame is there while the loop's body runs, so an element may point
 * into it, and is good for that iteration. Each sequence function notes what its
 * elements point into (func.yields): its frame, or what its arguments do. A seq
 * value carries the same as its elem_prov. */

/* Note that `fn` yields an element of provenance `p`, which holds `held`. */
static void note_yields(CheckCtx *ctx, Expr *fn, Provenance p, Provenance held) {
    flow_of(ctx, fn);
    Provenance *to[2] = { &fn->func.yields, &fn->func.yields_held };
    Provenance from[2] = { p, held };
    for (int i = 0; i < 2; i++) {
        if (prov_is_own_stack(from[i])) *to[i] = prov_stack_at(PROV_FRESH_LEVEL);
        else note_flow(to[i], from[i]);
    }
}

/* The provenance of the elements of the checked sequence `src`. */
static ProvPair seq_element_prov(CheckCtx *ctx, const Expr *src) {
    const Expr *fn = src->kind == EXPR_CALL && src->call.is_seq_run
                   ? named_fn(src->call.func, src->call.resolved_callee) : NULL;
    if (!fn) return (ProvPair){ src->elem_prov, src->elem_prov };
    return (ProvPair){ prov_at_call(ctx, src, fn, fn->func.yields),
                       prov_at_call(ctx, src, fn, fn->func.yields_held) };
}

/* Note, while inferring, that the sequence yields a `t`. */
static void note_yielded(LambdaCtx *owner, Type *t) {
    if (!owner->elem && t && !type_is_unknown(t)) owner->elem = t;
}

static Type *check_yield(CheckCtx *ctx, Expr *e) {
    LambdaCtx *owner = owner_fn(ctx->lambda_ctx);
    if (!owner || !owner->is_seq) {
        diag_error(e->loc, "yield requires an enclosing function");
        return poison(e);
    }
    Expr *v = e->yield_expr.value;
    Type *t = check_operand(ctx, v);
    if (!type_is_error(t) && (t->kind == TYPE_VOID || t->kind == TYPE_NEVER)) {
        diag_error(v->loc, "nothing to yield: this expression has no value");
        t = type_error();
    }
    if (ctx->inferring) {
        note_yielded(owner, t);
        return e->type = type_void();
    }
    if (type_is_error(t) || type_is_error(owner->elem)) return e->type = type_void();
    check_yielded_type(owner, v->loc, t);
    if (type_has_provenance(t)) note_yields(ctx, owner->fn, v->prov, v->elem_prov);
    v->checked = true;
    Expr *call = seq_typed(ctx, EXPR_CALL, e->loc, type_bool());
    call->call.func = seq_use(ctx, SEQ_CONSUMER, e->loc);
    call->call.args = arena_dup(ctx->arena, &v, 1, sizeof(Expr *));
    call->call.arg_count = 1;
    call->call.is_indirect = true;
    return become_step(ctx, e, call);
}

/* Check what a loop or a yield_all goes over. A call of a sequence function is
 * left as it is, for seq_run to complete. */
static Type *check_seq_source(CheckCtx *ctx, Expr *src) {
    ctx->seq_direct = src->kind == EXPR_CALL && !src->checked && !ctx->inferring;
    Type *t = check_operand(ctx, src);
    ctx->seq_direct = false;
    return t;
}

/* The call, not yet checked, that runs the sequence `src` (check_seq_source)
 * with `consumer`, and yields false if the consumer stopped it. */
static Expr *seq_run(CheckCtx *ctx, Expr *src, Expr *consumer) {
    Expr *run;
    int n = 0;
    if (src->kind == EXPR_CALL && src->call.is_seq_run) {
        run = arena_dup(ctx->arena, src, 1, sizeof *src);
        run->type = NULL;
        run->checked = false;
        n = src->call.arg_count;
        for (int i = 0; i < n; i++) src->call.args[i]->checked = true;
        if (src->call.eval_order) {
            run->call.eval_order = arena_alloc(ctx->arena, sizeof(int) * (size_t)(n + 1));
            memcpy(run->call.eval_order, src->call.eval_order, sizeof(int) * (size_t)n);
            run->call.eval_order[n] = n;
        }
        run->call.arg_names = NULL;
    } else {
        src->checked = true;
        run = seq_node(ctx, EXPR_CALL, src->loc);
        run->call.func = seq_node(ctx, EXPR_FIELD, src->loc);
        run->call.func->field.object = src;
        run->call.func->field.name = intern_cstr(ctx->intern, "run");
    }
    Expr **args = arena_alloc(ctx->arena, sizeof(Expr *) * (size_t)(n + 1));
    if (n) memcpy(args, src->call.args, sizeof(Expr *) * (size_t)n);
    args[n] = consumer;
    run->call.args = args;
    run->call.arg_count = n + 1;
    return run;
}

/* A call seq_run made of a sequence function. */
static Type *check_seq_run(CheckCtx *ctx, Expr *e) {
    Expr *f = e->call.func = arena_dup(ctx->arena, e->call.func, 1, sizeof(Expr));
    f->checked = false;
    if (f->kind == EXPR_IDENT) check_ident(ctx, f);     /* a local one may be captured */
    f->type = seq_run_type(ctx, f->type);
    for (int i = 0; i < e->call.arg_count; i++) check_expr(ctx, e->call.args[i]);
    return e->type = type_bool();
}

/* Tell expand.c that there is a sequence to look at in the outermost function. */
static void note_seq_use(CheckCtx *ctx) {
    LambdaCtx *lc = ctx->lambda_ctx;
    while (lc && !lc->is_top && lc->parent) lc = lc->parent;
    if (lc) lc->fn->func.uses_seq = true;
}

/* The checked call `e` of a sequence function, as a value: a seq holding the
 * arguments. */
static Type *make_seq(CheckCtx *ctx, Expr *e) {
    SrcLoc loc = e->loc;
    note_seq_use(ctx);
    Expr *call = arena_dup(ctx->arena, e, 1, sizeof *e);
    int n = call->call.arg_count;
    call->call.args = arena_dup(ctx->arena, e->call.args, n, sizeof(Expr *));
    Expr **stmts = arena_alloc(ctx->arena, sizeof(Expr *) * (size_t)(n + 1));
    Scope *saved = ctx->scope;
    ctx->scope = scope_new(ctx->arena, saved);
    for (int k = 0; k < n; k++) {
        int i = call_eval_arg(e, k);
        const char *name = arena_sprintf(ctx->arena, " arg%d", i);
        stmts[k] = seq_let(ctx, name, e->call.args[i], false);
        call->call.args[i] = seq_name(ctx, name, loc);
    }
    call->call.eval_order = NULL;
    call->call.is_seq_run = true;
    e->call.is_seq_run = true;
    ProvPair elements = seq_element_prov(ctx, e);

    Param *p = arena_alloc(ctx->arena, sizeof *p);
    p->name = intern_cstr(ctx->intern, SEQ_CONSUMER);
    p->type = seq_consumer_type(ctx, seq_elem(e->type));
    p->loc = loc;
    Expr *body = seq_run(ctx, call, seq_name(ctx, SEQ_CONSUMER, loc));
    for (int i = 0; i < n; i++) call->call.args[i]->checked = false;    /* captured there */
    Expr *lam = seq_node(ctx, EXPR_FUNC, loc);
    lam->func.params = p;
    lam->func.param_count = 1;
    lam->func.body = arena_dup(ctx->arena, &body, 1, sizeof(Expr *));
    lam->func.body_count = 1;

    Expr *lit = seq_node(ctx, EXPR_STRUCT_LIT, loc);
    lit->struct_lit.type_name = intern_cstr(ctx->intern, "seq");
    lit->struct_lit.fields = arena_alloc(ctx->arena, sizeof(FieldInit));
    lit->struct_lit.fields[0] = (FieldInit){ intern_cstr(ctx->intern, "run"), lam };
    lit->struct_lit.field_count = 1;
    Type *t = check_expr(ctx, lit);
    ctx->scope = saved;
    stmts[n] = lit;
    become_block(ctx, e, stmts, n + 1, t);
    e->prov = lit->prov;
    e->elem_prov = merge_prov(elements.prov, elements.elem_prov);
    return t;
}

static Type *check_yield_all(CheckCtx *ctx, Expr *e) {
    LambdaCtx *owner = owner_fn(ctx->lambda_ctx);
    if (!owner || !owner->is_seq) {
        diag_error(e->loc, "yield_all requires an enclosing function");
        return poison(e);
    }
    Expr *src = e->yield_expr.value, *end = e->yield_expr.range_end;
    Type *t = end ? check_operand(ctx, src) : check_seq_source(ctx, src);
    Type *elem = seq_elem(t);
    if (ctx->inferring) {
        if (end) {
            Type *et = check_operand(ctx, end);
            if (type_is_integer(t) && type_is_integer(et))
                note_yielded(owner, type_common_numeric(t, et));
        } else {
            note_yielded(owner, t->kind == TYPE_SLICE ? t->slice.elem : elem);
        }
        return e->type = type_void();
    }
    if (type_is_error(t)) return e->type = type_void();
    if (!elem && src->kind == EXPR_CALL && names_seq_fn(src->call.func))
        return e->type = type_void();       /* its elements have no type, which it reported */
    if (end || t->kind == TYPE_SLICE) {
        /* for x in xs do yield x */
        SrcLoc loc = e->loc;
        src->checked = true;
        Expr *y = seq_node(ctx, EXPR_YIELD, loc);
        y->yield_expr.value = seq_name(ctx, SEQ_ELEM, src->loc);
        memset(&e->for_expr, 0, sizeof e->for_expr);
        e->kind = EXPR_FOR;
        e->for_expr.var = intern_cstr(ctx->intern, SEQ_ELEM);
        e->for_expr.var_codegen_name = local_c_name(ctx->arena, "elem");
        e->for_expr.iter = src;
        e->for_expr.range_end = end;
        e->for_expr.body = arena_dup(ctx->arena, &y, 1, sizeof(Expr *));
        e->for_expr.body_count = 1;
        return check_for(ctx, e);
    }
    if (!elem) {
        diag_error(src->loc, "yield_all requires a sequence, slice or range, got %s", type_name(t));
        return poison(e);
    }
    if (type_is_error(owner->elem)) return e->type = type_void();
    check_yielded_type(owner, src->loc, elem);
    ProvPair ep = seq_element_prov(ctx, src);
    if (type_has_provenance(elem))
        note_yields(ctx, owner->fn, ep.prov, ep.elem_prov);
    Expr *run = seq_run(ctx, src, seq_name(ctx, SEQ_CONSUMER, e->loc));
    check_expr(ctx, run);
    if (e->yield_expr.is_tail) return become_leave(ctx, e, run);    /* a tail call */
    return become_step(ctx, e, run);
}

/* Mark a yield_all that is the last thing the statements do. */
static void mark_tail_yield(Expr **stmts, int count) {
    if (count == 0) return;
    Expr *e = stmts[count - 1];
    for (int i = 0; i < count; i++)
        if (stmts[i]->kind == EXPR_DEFER) return;
    switch (e->kind) {
    case EXPR_YIELD_ALL: e->yield_expr.is_tail = true; break;
    case EXPR_BLOCK:     mark_tail_yield(e->block.stmts, e->block.count); break;
    case EXPR_IF:
        mark_tail_yield(&e->if_expr.then_body, 1);
        if (e->if_expr.else_body) mark_tail_yield(&e->if_expr.else_body, 1);
        break;
    case EXPR_MATCH:
        for (int i = 0; i < e->match_expr.arm_count; i++)
            mark_tail_yield(e->match_expr.arms[i].body, e->match_expr.arms[i].body_count);
        break;
    default: break;
    }
}

/* Whether something in a loop body, not yet checked, leaves the function. */
static bool leaves_function(Expr *e, void *unused) {
    if (e->kind == EXPR_FUNC) return false;
    if (e->kind == EXPR_RETURN || e->kind == EXPR_YIELD || e->kind == EXPR_YIELD_ALL ||
        (e->kind == EXPR_UNARY_POSTFIX && e->unary_postfix.op == TOK_QUESTION))
        return true;
    return expr_any_child(e, leaves_function, unused);
}

/* Whether a `break` in a loop body, not yet checked, leaves that loop. */
static bool breaks_loop(Expr *e, void *unused) {
    if (e->kind == EXPR_FUNC || e->kind == EXPR_LOOP || e->kind == EXPR_FOR) return false;
    return e->kind == EXPR_BREAK || expr_any_child(e, breaks_loop, unused);
}

/* x? where a plain early return will not do: in a loop body over a sequence it
 * leaves the function around the loop, and in a sequence function it hands the
 * failure over as the last element. */
static Type *check_seq_propagation(CheckCtx *ctx, Expr *e) {
    LambdaCtx *owner = owner_fn(ctx->lambda_ctx);
    Expr *x = e->unary_postfix.operand;
    Type *xt = x->type;
    SrcLoc loc = e->loc;
    bool result = xt->kind == TYPE_RESULT;
    if (owner->is_seq && type_is_error(owner->elem)) return e->type;
    if (owner->is_seq && owner->elem->kind != xt->kind) {
        diag_error(loc, "propagation (?) in a sequence function hands the failure over as its "
            "last element, so the sequence must yield %s, but it yields %s",
            result ? "results" : "options", type_name(owner->elem));
        return poison(e);
    }
    if (!owner->is_seq) {       /* judged against the function's type at its end */
        Expr *copy = arena_dup(ctx->arena, e, 1, sizeof *e);
        DA_APPEND(owner->props, owner->prop_count, owner->prop_cap, copy);
    }
    x->checked = true;

    Expr *failure = seq_node(ctx, result ? EXPR_ERR : EXPR_DEFAULT, loc);
    if (result) failure->err_expr.code = seq_name(ctx, SEQ_VALUE, loc);
    Expr *fail[2] = { seq_node(ctx, EXPR_RETURN, loc), NULL };
    int fails = 1;
    if (owner->is_seq) {
        if (result) failure->err_expr.target = owner->elem->result.inner;
        else failure->default_expr.target = owner->elem;
        fail[1] = fail[0];
        fail[0] = seq_node(ctx, EXPR_YIELD, loc);
        fail[0]->yield_expr.value = failure;
        fails = 2;
    } else {
        fail[0]->return_expr.value = failure;
        fail[0]->return_expr.fails = true;
    }

    Type *inner = result ? xt->result.inner : xt->option.inner;
    bool empty = inner->kind == TYPE_VOID;
    MatchArm *arms = arena_alloc(ctx->arena, sizeof(MatchArm) * 2);
    memset(arms, 0, sizeof(MatchArm) * 2);
    Pattern *bind = arena_alloc(ctx->arena, sizeof(Pattern));
    bind->kind = PAT_BINDING;
    bind->loc = loc;
    bind->binding.name = intern_cstr(ctx->intern, SEQ_VALUE);
    Expr *value = empty ? seq_node(ctx, EXPR_VOID_LIT, loc) : seq_name(ctx, SEQ_VALUE, loc);
    for (int i = 0; i < 2; i++) {
        Pattern *p = arena_alloc(ctx->arena, sizeof(Pattern));
        p->loc = loc;
        p->kind = i == 0 ? (result ? PAT_OK : PAT_SOME) : (result ? PAT_ERR : PAT_NONE);
        if (i == 0 ? !empty : result)
            p->some_pat.inner = i == 0 ? bind : arena_dup(ctx->arena, bind, 1, sizeof *bind);
        arms[i].pattern = p;
        arms[i].loc = loc;
        arms[i].body_count = i == 0 ? 1 : fails;
        arms[i].body = arena_dup(ctx->arena, i == 0 ? &value : fail, arms[i].body_count,
                                 sizeof(Expr *));
    }
    memset(&e->match_expr, 0, sizeof e->match_expr);
    e->kind = EXPR_MATCH;
    e->match_expr.subject = x;
    e->match_expr.arms = arms;
    e->match_expr.arm_count = 2;
    e->type = NULL;
    Type *t = check_expr(ctx, e);
    e->checked = true;
    return t;
}

/* A for loop over the sequence `e->for_expr.iter`, checked, of `elem`s. */
static Type *check_seq_for(CheckCtx *ctx, Expr *e, Type *elem) {
    SrcLoc loc = e->loc;
    Expr **user = e->for_expr.body;
    int count = e->for_expr.body_count;
    LambdaCtx *lc = ctx->lambda_ctx, *owner = owner_fn(lc);
    bool nested = lc && lc->for_body, leaves = false, breaks = false;
    note_seq_use(ctx);
    for (int i = 0; i < count; i++) {
        leaves = leaves || leaves_function(user[i], NULL);
        breaks = breaks || breaks_loop(user[i], NULL);
    }
    leaves = leaves && owner;

    Scope *saved = ctx->scope;
    ctx->scope = scope_new(ctx->arena, saved);
    Expr *stmts[6];
    int n = 0;
    Expr *result_let = NULL;
    if (leaves && !nested) {
        if (!owner->exit_type) {
            owner->exit_type = arena_alloc(ctx->arena, sizeof(Type));
            *owner->exit_type = owner->is_seq ? *type_bool() : *type_unresolved();
        }
        owner->left_used = owner->result_used = false;
        stmts[n++] = seq_let(ctx, SEQ_LEFT, seq_bool(ctx, false, loc), true);
        Expr *none = seq_typed(ctx, EXPR_DEFAULT, loc, owner->exit_type);
        none->default_expr.target = owner->exit_type;
        stmts[n++] = result_let = seq_let(ctx, SEQ_RESULT, none, true);
    }

    Expr *body = seq_node(ctx, EXPR_BLOCK, loc);
    body->block.stmts = user;
    body->block.count = count;
    Expr *steps[4];
    int k = 0;
    if (e->for_expr.index_var) {
        if (e->for_expr.index_var == e->for_expr.var)
            diag_error(e->for_expr.index_var_loc, "duplicate binding '%s' in for-loop header",
                       e->for_expr.index_var);
        Expr *zero = seq_typed(ctx, EXPR_INT_LIT, loc, type_int64());
        zero->int_lit.lit_type = type_int64();
        stmts[n++] = seq_let(ctx, SEQ_COUNT, zero, true);
        Expr *index = seq_node(ctx, EXPR_LET, loc);
        index->let_expr.let_name = e->for_expr.index_var;
        index->let_expr.let_name_loc = e->for_expr.index_var_loc;
        index->let_expr.made_up = true;
        index->let_expr.let_init = seq_name(ctx, SEQ_COUNT, loc);
        steps[k++] = index;
        Expr *one = seq_typed(ctx, EXPR_INT_LIT, loc, type_int64());
        one->int_lit.lit_type = type_int64();
        one->int_lit.value = 1;
        Expr *sum = seq_node(ctx, EXPR_BINARY, loc);
        sum->binary.op = TOK_PLUS;
        sum->binary.left = seq_name(ctx, SEQ_COUNT, loc);
        sum->binary.right = one;
        Expr *step = seq_node(ctx, EXPR_ASSIGN, loc);
        step->assign.target = seq_name(ctx, SEQ_COUNT, loc);
        step->assign.value = sum;
        steps[k++] = step;
    }
    if (e->for_expr.var_pattern) {
        Expr *take = seq_node(ctx, EXPR_LET_DESTRUCT, loc);
        take->let_destruct.pattern = e->for_expr.var_pattern;
        take->let_destruct.init = seq_name(ctx, SEQ_ELEM, loc);
        steps[k++] = take;
    }
    steps[k++] = body;

    Param *p = arena_alloc(ctx->arena, sizeof *p);
    p->name = e->for_expr.var ? e->for_expr.var : intern_cstr(ctx->intern, SEQ_ELEM);
    p->loc = e->for_expr.var ? e->for_expr.var_loc : loc;
    p->type = elem;
    Expr *lam = seq_node(ctx, EXPR_FUNC, loc);
    lam->func.params = p;
    lam->func.param_count = 1;
    lam->func.body = arena_dup(ctx->arena, steps, k, sizeof(Expr *));
    lam->func.body_count = k;
    lam->func.for_body = true;
    lam->func.for_breaks = breaks;
    ProvPair ep = seq_element_prov(ctx, e->for_expr.iter);
    if (type_has_provenance(elem)) {
        lam->func.yields = ep.prov;
        lam->func.yields_held = ep.elem_prov;
    }

    Expr *run = seq_run(ctx, e->for_expr.iter, lam);
    LetToFunc handoff = ctx->pending;
    ctx->pending = (LetToFunc){0};
    check_expr(ctx, run);
    ctx->pending = handoff;

    /* `checked` and `unguarded` reach a loop's body, and do not reach a function's. */
    Expr *inner = body;
    for (int axis = 0; axis < 2; axis++) {
        if (!(axis ? ctx->overflow_checked : ctx->guards_suppressed)) continue;
        Expr *copy = arena_dup(ctx->arena, inner, 1, sizeof *inner);
        memset(&body->guard, 0, sizeof body->guard);
        body->kind = EXPR_GUARD;
        body->guard.body = copy;
        body->guard.is_overflow_axis = axis;
        body->guard.enable = axis;
        body->guard.inherited = true;
    }

    /* The body stops the sequence to leave the function, or to `break`. Only a
     * loop with both has to ask which it was. */
    if (!leaves || breaks) stmts[n++] = run;
    if (leaves) {
        Expr *out = seq_typed(ctx, EXPR_RETURN, loc, type_never());
        Expr *test = seq_typed(ctx, EXPR_IF, loc, type_void());
        if (breaks) owner->left_used = true;
        test->if_expr.cond = breaks ? seq_use(ctx, SEQ_LEFT, loc) : seq_not(ctx, run);
        test->if_expr.then_body = out;
        if (nested || (owner->is_seq && !owner->result_used)) {
            become_return(ctx, out, false);
        } else {
            out->return_expr.value = seq_use(ctx, SEQ_RESULT, loc);
            struct SeqPatch *x = arena_alloc(ctx->arena, sizeof *x);
            *x = (struct SeqPatch){ owner->seq_exits, result_let, out };
            owner->seq_exits = x;
        }
        stmts[n++] = test;
    }
    if (leaves && !nested) {        /* stmts[0] and [1]: `left` and `result` */
        if (!owner->left_used) memmove(stmts, stmts + 1, sizeof *stmts * (size_t)--n);
        int at = owner->left_used;
        if (owner->is_seq && !owner->result_used)
            memmove(stmts + at, stmts + at + 1, sizeof *stmts * (size_t)(--n - at));
    }
    ctx->scope = saved;
    return become_block(ctx, e, stmts, n, type_void());
}

/* The function's return type is known: put it where its loops over sequences
 * keep what it returns, or drop those places when it returns nothing. */
static void settle_seq_exits(LambdaCtx *lc, Type *ret) {
    if (!lc->exit_type || lc->is_seq) return;
    bool none = ret->kind == TYPE_VOID || ret->kind == TYPE_NEVER;
    *lc->exit_type = *ret;
    for (struct SeqPatch *x = lc->seq_exits; x && none; x = x->next) {
        x->node->kind = EXPR_VOID_LIT;
        x->ret->return_expr.value = NULL;
    }
    for (struct SeqPatch *f = lc->seq_fails; f; f = f->next) {
        if (f->node->kind == EXPR_ERR)
            f->node->err_expr.target = ret->kind == TYPE_RESULT ? ret->result.inner : type_error();
        else
            f->node->default_expr.target = ret;
    }
}

/* The element type of sequence function `e`, about to be checked with its
 * hand-off in ctx->pending: what the inference of recursive functions found, or
 * what checking a copy of the body finds. */
static Type *infer_seq_elem(CheckCtx *ctx, Expr *e) {
    Type *known = ctx->pending.fn_sym ? ctx->pending.fn_sym->type : ctx->pending.self_type;
    Type *elem = known && known->kind == TYPE_FUNC ? seq_elem(known->func.return_type) : NULL;
    if (elem) return elem;
    LetToFunc handoff = ctx->pending;
    bool top = ctx->is_top_level_init, saved_static = ctx->in_static_init;
    set_inferring(ctx, true);
    int mark = diag_muted_count();
    Type *t = check_func(ctx, expr_clone(ctx->arena, e));
    bool explained = diag_muted_count() > mark;
    diag_forget_muted(mark);
    set_inferring(ctx, false);
    ctx->pending = handoff;
    ctx->is_top_level_init = top;
    ctx->in_static_init = saved_static;
    elem = t->kind == TYPE_FUNC ? seq_elem(t->func.return_type) : NULL;
    if (elem) return elem;
    if (!explained)
        diag_error(e->loc, "cannot tell what this sequence yields: every element comes from "
            "the sequence itself, so there is none to start from");
    return type_error();
}

/* ---- Recursive return types: types that do not depend on the unknown part ---- */

static Symbol *struct_lit_symbol(CheckCtx *ctx, Expr *e, Symbol **hidden);

/* The type an expression that came out poison has all the same: one that is the
   same whatever the part of unknown type turns out to be. NULL when there is
   none. Its operands have been checked. Only for inference. */
static Type *type_despite_unknown(CheckCtx *ctx, Expr *e) {
    Arena *a = ctx->arena;
    SrcLoc saved_loc = ctx->type_loc;
    ctx->type_loc = e->loc;
    Type *t = NULL;
    switch (e->kind) {
    case EXPR_CAST:
        /* A cast to str of a const cstr comes out const, so that one depends. */
        t = resolve_type(ctx, e->cast.target);
        if (is_str_type(t)) t = NULL;
        break;
    case EXPR_STRUCT_LIT: {
        Symbol *hidden;
        Symbol *sym = struct_lit_symbol(ctx, e, &hidden);
        if (sym && !hidden && sym->kind == DECL_STRUCT && !sym->is_generic && sym->type &&
            sym->type->kind == TYPE_STRUCT)
            t = sym->type;
        break;
    }
    case EXPR_ARRAY_LIT:
        t = resolve_type(ctx, e->array_lit.elem_type);
        if (type_is_error(t)) break;
        t = type_slice(a, t);
        if (e->array_lit.is_const) t = type_make_const(a, t);
        break;
    case EXPR_SLICE_LIT:
        t = resolve_type(ctx, e->slice_lit.elem_type);
        if (type_is_error(t)) break;
        t = type_slice(a, t);
        if (e->slice_lit.is_const) t = type_make_const(a, t);
        break;
    case EXPR_ALLOC: {
        t = e->alloc_expr.alloc_type ? resolve_type(ctx, e->alloc_expr.alloc_type) : NULL;
        if (!t || type_is_error(t)) break;
        t = e->alloc_expr.size_expr && !e->alloc_expr.alloc_raw ? type_slice(a, t)
                                                                : type_pointer(a, t);
        if (!e->alloc_expr.is_stack) t = type_option(a, t);
        break;
    }
    case EXPR_BINARY:
        switch (e->binary.op) {
        case TOK_EQEQ: case TOK_BANGEQ: case TOK_LT: case TOK_GT: case TOK_LTEQ:
        case TOK_GTEQ: case TOK_AMPAMP: case TOK_PIPEPIPE:
            t = type_bool();
            break;
        case TOK_COMPARE: t = type_int32(); break;
        case TOK_LTLT: case TOK_GTGT: t = e->binary.left->type; break;
        default: break;
        }
        break;
    case EXPR_UNARY_PREFIX:
        if (e->unary_prefix.op == TOK_BANG) t = type_bool();
        break;
    case EXPR_HASH:      t = type_int64(); break;
    case EXPR_BIT_CAST:  t = resolve_type(ctx, e->bit_cast_expr.target); break;
    case EXPR_ENUM_OF:
        t = resolve_type(ctx, e->enum_of_expr.target);
        if (!type_is_error(t)) t = type_option(a, t);
        break;
    case EXPR_ERR:
        t = resolve_type(ctx, e->err_expr.target);
        if (!type_is_error(t)) t = type_result(a, t);
        break;
    case EXPR_ERROR_NAME: t = type_option(a, type_const_str()); break;
    case EXPR_INTERP_STRING:
        t = e->interp_string.is_cstr ? type_pointer(a, type_uint8()) : type_str();
        break;
    case EXPR_INDEX: {
        Type *o = e->index.object->type;
        t = !o ? NULL : o->kind == TYPE_SLICE ? o->slice.elem
          : o->kind == TYPE_POINTER ? o->pointer.pointee : NULL;
        break;
    }
    case EXPR_IF: {
        Type *l = e->if_expr.then_body->type;
        Type *r = e->if_expr.else_body ? e->if_expr.else_body->type : type_void();
        t = type_is_unknown(l) ? r : type_is_unknown(r) ? l : unify_branch(l, r);
        if (t && t->kind == TYPE_NEVER && (type_is_unknown(l) || type_is_unknown(r))) t = NULL;
        break;
    }
    case EXPR_CALL: {
        const Expr *f = e->call.func;
        if (f->kind == EXPR_IDENT && f->ident.builtin_fn == BUILTIN_FN_HASH) {
            t = type_int64();
        } else if (f->type && f->type->kind == TYPE_UNION && !type_contains_type_var(f->type)) {
            t = f->type;        /* a variant's constructor */
        } else if (f->type && (f->type->kind == TYPE_FUNC || f->type->kind == TYPE_C_FUNC) &&
                   !type_contains_type_var(f->type)) {
            t = f->type->func.return_type;
        }
        break;
    }
    case EXPR_ASSERT: case EXPR_ASSIGN: case EXPR_FREE: case EXPR_ATOMIC_STORE:
        t = type_void();
        break;
    case EXPR_ATOMIC_LOAD: case EXPR_ATOMIC_RMW: {
        Type *p = e->kind == EXPR_ATOMIC_LOAD ? e->atomic_load.ptr->type : e->atomic_rmw.ptr->type;
        if (p && p->kind == TYPE_POINTER) t = p->pointer.pointee;
        break;
    }
    default:
        break;
    }
    ctx->type_loc = saved_loc;
    return t && !type_is_unknown(t) ? t : NULL;
}

/* The type of a function whose body ends with a value of type `tail`, given the
 * returns in `lc`: the tail's, or, when that is unknown or the tail completes on
 * no path (a trailing `return`, a `match` whose every arm returns), the first
 * one a returned value has; void for a bare `return`, or when there is no
 * result at all. check_returns then holds every return to it.
 *
 * While inferring, the answer may be an unknown type: TYPE_UNRESOLVED when
 * every result is another call's, handed on, and else poison. */
static Type *result_type(CheckCtx *ctx, const LambdaCtx *lc, Type *tail) {
    if (ctx->inferring ? !type_is_unknown(tail) && tail->kind != TYPE_NEVER
                       : tail->kind != TYPE_NEVER)
        return tail;
    bool bare = false;
    Type *unknown = tail->kind == TYPE_NEVER ? NULL : tail;
    for (int i = 0; i < lc->return_count; i++) {
        Expr *v = lc->returns[i]->return_expr.value;
        if (!v) { bare = true; continue; }
        if (!v->type || v->type->kind == TYPE_NEVER) continue;
        if (!type_is_unknown(v->type)) return v->type;
        if (!unknown || type_is_error(v->type)) unknown = v->type;
    }
    return bare || !unknown || !ctx->inferring ? type_void() : unknown;
}

/* Whether `e`, a lambda or part of one, uses a type variable. */
static bool uses_type_var(Expr *e, void *unused) {
    const Type *target = e->kind == EXPR_SIZE_OF  ? e->size_of_expr.target
                       : e->kind == EXPR_ALIGN_OF ? e->align_of_expr.target
                       : e->kind == EXPR_ALLOC    ? e->alloc_expr.alloc_type : NULL;
    if (e->kind == EXPR_TYPE_VAR_REF || (e->type && type_contains_type_var(e->type)) ||
        (target && type_contains_type_var((Type *)target)))
        return true;
    if (e->kind == EXPR_CALL)
        for (int i = 0; i < e->call.type_arg_count; i++)
            if (type_contains_type_var(e->call.type_args[i])) return true;
    return expr_any_child(e, uses_type_var, unused);
}

typedef struct {
    CheckCtx *ctx;
    const Param *param;
} DefaultFns;

/* Make each lambda in the default `e` that uses type variables a generic
 * function (func.default_fn), over the variables of the function it is
 * declared in. A call that uses the default passes an instance of it
 * (default_fn_inst), so there is one function for each set of types, and it
 * is checked only for the types of such calls. */
static void make_default_fns(Expr *e, void *default_fns) {
    DefaultFns *d = default_fns;
    CheckCtx *ctx = d->ctx;
    if (e->kind != EXPR_FUNC) {
        expr_for_each_child(e, make_default_fns, default_fns);
        return;
    }
    if (!uses_type_var(e, NULL)) return;
    Decl *decl = arena_alloc(ctx->arena, sizeof *decl);
    *decl = (Decl){ .kind = DECL_LET, .loc = e->loc };
    decl->let.name = arena_sprintf(ctx->arena, "default of %s", d->param->name);
    decl->let.codegen_name = e->func.lifted_name;
    decl->let.init = e;
    decl->let.is_generic = true;
    decl->let.resolved_type = e->type;
    Symbol *sym = arena_alloc(ctx->arena, sizeof *sym);
    *sym = (Symbol){ .name = decl->let.name, .kind = DECL_LET, .decl = decl, .type = e->type,
                     .is_generic = true };
    /* A variable that <> and a parameter both have is listed twice there. */
    sym->type_params = arena_alloc(ctx->arena,
                                   sizeof(char *) * (size_t)(ctx->active_type_var_count + 1));
    for (int i = 0; i < ctx->active_type_var_count; i++) {
        const char *v = ctx->active_type_vars[i];
        bool seen = false;
        for (int k = 0; k < sym->type_param_count; k++) seen = seen || sym->type_params[k] == v;
        if (!seen) sym->type_params[sym->type_param_count++] = v;
    }
    e->func.default_fn = sym;
    e->func.lifted_name = NULL;     /* a function of its own, not one to lift */
}

/* Find the function behind each local name for one in the default `e`: what
 * makes it a constant (static_fn_of). */
static void resolve_local_fns(Expr *e, void *ctx) {
    (void)static_fn_of(ctx, e);
    if (e->kind != EXPR_FUNC) expr_for_each_child(e, resolve_local_fns, ctx);
}

/* Check the default of parameter `p`, whose type is resolved, in the scope the
 * function is declared in: a constant expression of the parameter's type.
 * Returns what a call that leaves the argument out copies, or NULL after
 * reporting. */
static Expr *check_param_default(CheckCtx *ctx, Param *p) {
    int errs = diag_error_count();
    Type *t = check_let_init(ctx, p->default_value);
    if (type_is_error(t) || type_is_error(p->type)) return NULL;
    resolve_local_fns(p->default_value, ctx);
    Expr *v = p->default_value;
    if (!type_eq(t, p->type)) {
        if (!type_can_widen(t, p->type)) {
            diag_error(v->loc, "the default of parameter '%s': expected %s, got %s",
                p->name, type_name(p->type), type_name(t));
            return NULL;
        }
        v = wrap_widen(ctx, v, p->type);
    }
    Expr *folded = const_fold_expr(ctx, v);
    bool constant = folded && is_const_expr(folded);
    if (diag_error_count() > errs) return NULL;
    if (!constant) {
        bool closure = v->kind == EXPR_IDENT && v->ident.is_local && !v->ident.is_mut &&
                       v->ident.local_fn;
        diag_error(v->loc, "the default of parameter '%s' must be a constant expression%s%s%s",
            p->name, closure ? "; '" : "", closure ? v->ident.name : "",
            closure ? "' captures a variable" : "");
        return NULL;
    }
    make_default_fns(v, &(DefaultFns){ ctx, p });
    /* A number is its value; anything else is evaluated as written, so a
     * constant's storage stays the constant's. */
    ConstScalar scalar;
    return const_read_scalar(folded, &scalar) ? folded : v;
}

/* Check the parameter defaults of `fn`, before its body, which may call it.
 * `named`: a `let` declares it, so calls reach it by name. A function's type
 * does not carry its defaults, so one that is only a value has no use for
 * them. */
static void check_param_defaults(CheckCtx *ctx, Expr *fn, bool named) {
    for (int i = 0; i < fn->func.param_count; i++) {
        Param *p = &fn->func.params[i];
        if (!p->default_value) continue;
        if (!named) {
            diag_error(p->default_value->loc, "parameter '%s' cannot have a default: this "
                "function is a value, and a default is used only by a call that names the "
                "function a `let` declares", p->name);
            for (; i < fn->func.param_count; i++) fn->func.params[i].default_bad = true;
            return;
        }
        p->default_arg = check_param_default(ctx, p);
        p->default_bad = !p->default_arg;
    }
}

/* A function or lambda: its parameters, its body in a fresh scope with
 * capture tracking, and its return type, derived from the body and every
 * return. */
static Type *check_func(CheckCtx *ctx, Expr *e) {
    /* If this function was already type-checked (e.g., during on-demand
     * checking of a forward-referenced function), return the cached result.
     * Re-checking would assign different codegen names from a new scope. */
    if (e->type) return e->func.is_seq ? e->func.seq_type : e->type;
    if (e->func.is_seq && !ctx->is_top_level_init && !ctx->pending.self_name) {
        diag_error(e->loc, "a sequence function needs a name to be called by: bind it with 'let'");
        return poison(e);
    }
    Type *elem = e->func.is_seq && !ctx->inferring ? infer_seq_elem(ctx, e) : NULL;
    bool is_top = ctx->is_top_level_init;
    ctx->is_top_level_init = false;
    bool saved_static = ctx->in_static_init;
    ctx->in_static_init = false;

    /* Create function type from params */
    int pc = e->func.param_count;
    Type **ptypes = NULL;
    if (pc > 0) {
        ptypes = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)pc);
    }

    /* Validate explicit type vars: no parameter that every call passes may
     * mention one, since the argument would decide it. One with a default may be
     * left out, and a default decides nothing. */
    for (int i = 0; i < e->func.explicit_type_var_count; i++) {
        const char *tv = e->func.explicit_type_vars[i];
        for (int j = 0; j < pc; j++) {
            if (!e->func.params[j].default_value &&
                type_contains_type_var(e->func.params[j].type)) {
                const char **vars = NULL;
                int vc = 0, vcap = 0;
                type_collect_vars(e->func.params[j].type, &vars, &vc, &vcap);
                for (int k = 0; k < vc; k++) {
                    if (vars[k] == tv || strcmp(vars[k], tv) == 0) {
                        diag_error(e->loc,
                            "type variable %s is written in <>, but parameter '%s' already decides "
                            "it: leave it out of <>, or give the parameter a default",
                            tv, e->func.params[j].name);
                        free(vars);
                        goto done_explicit_check;
                    }
                }
                free(vars);
            }
        }
        done_explicit_check:;
    }

    /* A lambda cannot be generic: there is no instantiation machinery for
     * locals, so a type variable in a lambda's parameter types is only
     * meaningful when it is one of the enclosing generic function's type
     * variables (fixed per instantiation). Any other is rejected, here for
     * explicit <> vars and in the parameter loop below. */
    if (!is_top && e->func.explicit_type_var_count > 0)
        diag_error(e->loc, "a lambda cannot declare explicit type variables");

    /* Create inner scope for function body with lambda boundary */
    Scope *inner = scope_new(ctx->arena, ctx->scope);
    inner->is_lambda_boundary = true;
    inner->is_loop_body = e->func.for_body;
    /* A function body: loops count from here. */
    inner->loop_level = e->func.for_body ? inner->loop_level + 1 : 0;
    for (int i = 0; i < pc; i++) {
        ctx->type_loc = e->func.params[i].loc;  /* precise loc for unknown-type errors */
        ptypes[i] = resolve_type(ctx, e->func.params[i].type);
        if (ptypes[i]->kind == TYPE_FIXED_ARRAY) {
            diag_error(e->func.params[i].loc,
                "fixed-size array types are only valid in struct field declarations");
            ptypes[i] = type_error();
        }
        if (!is_top && type_contains_type_var(ptypes[i])) {
            const char **vars = NULL;
            int vc = 0, vcap = 0;
            type_collect_vars(ptypes[i], &vars, &vc, &vcap);
            for (int k = 0; k < vc; k++) {
                bool bound = false;
                for (int m = 0; m < ctx->active_type_var_count; m++) {
                    if (ctx->active_type_vars[m] == vars[k] ||
                        strcmp(ctx->active_type_vars[m], vars[k]) == 0) {
                        bound = true;
                        break;
                    }
                }
                if (!bound) {
                    diag_error(e->func.params[i].loc,
                        "type variable %s is not bound by an enclosing generic function; a lambda cannot introduce its own type variables",
                        vars[k]);
                    ptypes[i] = type_error();
                    break;
                }
            }
            free(vars);
        }
        e->func.params[i].type = ptypes[i];
        /* Unique codegen name (see local_c_name); the FC lookup name stays
         * raw so source references still resolve. Decl emission reads the
         * same field. */
        if (!e->func.params[i].codegen_name)
            e->func.params[i].codegen_name =
                local_c_name(ctx->arena, e->func.params[i].name);
        /* The parameters share one scope, so a second of one name would hide the
         * first from the whole body. */
        for (int j = 0; j < i; j++)
            if (e->func.params[j].name == e->func.params[i].name &&
                !is_wildcard_name(e->func.params[i].name)) {
                diag_error(e->func.params[i].loc, "duplicate parameter name '%s'",
                    e->func.params[i].name);
                break;
            }
        /* Flagged as a parameter so the LSP hovers it as name: type with no
         * doc-comment scan (a param has no doc of its own; the line above
         * it holds the function decl or an earlier param). Other
         * block-locals (let/for/match) keep their doc scan. */
        LocalBinding *b = scope_add(inner, e->func.params[i].name, e->func.params[i].codegen_name,
                                    ptypes[i], false, e->func.params[i].loc);
        b->is_param = !e->func.for_body;
        if (e->func.for_body) {
            Provenance once = prov_stack_at(inner->loop_level);
            b->kind = BIND_FOR;
            b->prov = prov_is_fresh(e->func.yields) ? once : e->func.yields;
            b->elem_prov = prov_is_fresh(e->func.yields_held) ? once : e->func.yields_held;
        } else {
            if (type_has_provenance(ptypes[i])) b->prov = prov_item(i, false);
            if (type_holds_provenance(ptypes[i])) b->elem_prov = prov_item(i, true);
        }
    }
    if (e->func.for_body) pretaint_loop_body(ctx, inner, e->func.body, e->func.body_count);

    if (elem) {
        Param *params = arena_alloc(ctx->arena, sizeof(Param) * (size_t)(pc + 1));
        memset(params, 0, sizeof(Param) * (size_t)(pc + 1));
        if (pc) memcpy(params, e->func.params, sizeof(Param) * (size_t)pc);
        Param *k = &params[pc];
        k->name = intern_cstr(ctx->intern, SEQ_CONSUMER);
        k->codegen_name = local_c_name(ctx->arena, "consumer");
        k->type = seq_consumer_type(ctx, elem);
        k->loc = e->loc;
        scope_add(inner, k->name, k->codegen_name, k->type, false, k->loc)->is_param = true;
        e->func.params = params;
        mark_tail_yield(e->func.body, e->func.body_count);
    }

    /* Take the hand-off from the `let` this lambda initializes. Clearing it
       scopes it to this body: a nested or anonymous lambda checked within
       finds it empty, so it cannot see the enclosing binding as its own name
       or anchor the enclosing function's return type on its branches. The
       binding's own name goes in the body's inner scope, so references to it
       resolve as a local, not a capture. */
    LetToFunc handoff = ctx->pending;
    ctx->pending = (LetToFunc){0};
    const char *self_name = handoff.self_name;
    const char *self_cg = handoff.self_codegen;
    if (self_name)
        scope_add(inner, self_name, self_cg, handoff.self_type, false,
                  handoff.self_loc)->named_fn = e;

    /* Push lambda context for capture tracking */
    LambdaCtx lctx = { .parent = ctx->lambda_ctx, .fn = e, .is_top = is_top, .is_seq = e->func.is_seq,
                       .for_body = e->func.for_body, .elem = elem };
    if (self_name) {
        lctx.self_name = self_name;
        lctx.self_codegen_name = self_cg;
    }
    LambdaCtx *saved_lambda = ctx->lambda_ctx;
    ctx->lambda_ctx = &lctx;

    /* A top-level function binds its type variables (param vars + explicit
       <> vars) for the whole body, so lambdas inside a generic body may use
       them; lambdas inherit the enclosing set unchanged. */
    const char **saved_atv = ctx->active_type_vars;
    int saved_atvc = ctx->active_type_var_count;
    Symbol *saved_afs = ctx->active_fn_sym;
    const char **atv = NULL;
    if (is_top) {
        int atvc = 0, atvcap = 0;
        for (int i = 0; i < pc; i++)
            type_collect_vars(ptypes[i], &atv, &atvc, &atvcap);
        for (int i = 0; i < e->func.explicit_type_var_count; i++)
            DA_APPEND(atv, atvc, atvcap, e->func.explicit_type_vars[i]);
        ctx->active_type_vars = atv;
        ctx->active_type_var_count = atvc;
        /* The decl's own init; a nested lambda keeps the enclosing set. */
        ctx->active_fn_sym = handoff.fn_sym;
    }

    if (!ctx->inferring) check_param_defaults(ctx, e, is_top || self_name);

    /* A loop around the function is not one its break and continue can leave. */
    Type **saved_break = ctx->loop_break_type;
    ProvPair *saved_break_prov = ctx->loop_break_prov;
    bool saved_in_for = ctx->in_for;
    lctx.in_loop = saved_break || (lctx.parent && lctx.parent->for_body);
    ctx->loop_break_type = NULL;
    ctx->loop_break_prov = NULL;
    ctx->in_for = false;

    Scope *saved = ctx->scope;
    ctx->scope = inner;
    bool runs = e->func.is_seq || e->func.for_body;     /* its last value is dropped */
    Type *ret = check_block(ctx, e->func.body, e->func.body_count, /*tail_used=*/!runs);
    if (runs && !ctx->inferring) {
        Expr **body = arena_alloc(ctx->arena, sizeof(Expr *) * (size_t)(e->func.body_count + 1));
        memcpy(body, e->func.body, sizeof(Expr *) * (size_t)e->func.body_count);
        body[e->func.body_count++] = seq_bool(ctx, true, e->loc);
        e->func.body = body;
        ret = type_bool();
    }
    ctx->scope = saved;
    ctx->loop_break_type = saved_break;
    ctx->loop_break_prov = saved_break_prov;
    ctx->in_for = saved_in_for;
    if (is_top) {
        ctx->active_type_vars = saved_atv;
        ctx->active_type_var_count = saved_atvc;
        ctx->active_fn_sym = saved_afs;
        free(atv);
    }
    if (!runs) ret = result_type(ctx, &lctx, ret);
    else if (ctx->inferring) ret = lctx.elem ? seq_of(ctx, lctx.elem) : type_unresolved();
    settle_seq_exits(&lctx, ret);

    /* Reject unconditional infinite self-recursion. If every path through the
       body reaches a direct self-recursive call before it can return or
       complete, the function never returns and its generated C trips the C
       compiler's -Winfinite-recursion (in -Wall -Werror), so report a clear
       FC error instead. Mutual recursion (a calls b calls a) is not flagged:
       gcc doesn't flag it either. An intentional infinite loop is written with
       `loop`, which makes no self-call. The return type is poisoned so
       dependents (e.g. a binding of the result) don't also error. */
    if (!ctx->inferring) {
        if (always_self_recurses(is_top ? handoff.fn_sym : NULL, e)) {
            diag_error(e->loc, "this function never returns: it calls itself on every "
                "path with no base case; use 'loop' for an intentional infinite loop");
            ret = type_error();
        }
        if (lctx.prop_count > 0 && !type_is_error(ret)) check_propagations(&lctx, ret);
        if (!type_is_error(ret)) check_returns(&lctx, ret);
    }

    /* Pop lambda context */
    ctx->lambda_ctx = saved_lambda;
    ctx->in_static_init = saved_static;

    /* Transfer captures to the AST node. lctx.entries is a malloc'd DA_APPEND
     * array; copy it into the arena so it is reclaimed with the AST (the
     * language server frees the arena after each analysis) and free the
     * temp. lctx.returns and lctx.props are scratch for the checks above. */
    e->func.captures = arena_dup(ctx->arena, lctx.entries, lctx.count, sizeof(Capture));
    e->func.capture_count = lctx.count;
    free(lctx.entries);
    free(lctx.returns);
    free(lctx.props);

    /* Record self-recursion result for codegen: materialize the self fat pointer
       only when the name was actually referenced, keeping generated C -Werror-clean. */
    if (self_name) {
        e->func.self_codegen_name = self_cg;
        e->func.self_referenced = lctx.self_referenced;
    }

    if (!is_top && !e->func.for_body && !ctx->inferring) check_made_closure(ctx, e);

    /* A capturing closure's context has one slot per site in the creating
       frame, reused on each iteration of a loop around the site. */
    if (lctx.count > 0)
        e->prov = prov_stack_at(ctx->scope->loop_level);

    /* Generate lifted_name for lambdas (non-top-level functions) */
    if (!is_top) {
        e->func.lifted_name = arena_sprintf(ctx->arena, "_fn_%d", local_id_counter++);
    }
    const Symbol *self_sym = is_top ? handoff.fn_sym : NULL;

    /* The body's value is returned implicitly. */
    if (e->func.body_count > 0) {
        Expr *last = e->func.body[e->func.body_count - 1];
        check_returned_value(ctx, e, last, last->loc);
    }

    /* Build function type */
    Type *ft = arena_alloc(ctx->arena, sizeof(Type));
    ft->kind = TYPE_FUNC;
    ft->func.param_types = ptypes;
    ft->func.param_count = pc;
    ft->func.return_type = ret;
    ft->func.type_params = e->func.explicit_type_vars;
    ft->func.type_param_count = e->func.explicit_type_var_count;
    e->type = ft;
    if (elem) {
        ft->func.return_type = type_is_error(elem) ? type_error() : seq_of(ctx, elem);
        e->func.seq_type = ft;
        e->type = seq_run_type(ctx, ft);
        e->func.param_count++;
    }
    if (lctx.calls_self || (elem && !ctx->inferring))
        mark_self_tail_block(e->func.body, e->func.body_count,
                             (TailWalk){ { self_sym, e }, true, false });
    return ft;
}

/* The struct a field access reads from: the object's type, or for a field
 * through a pointer the pointee. */
static Type *field_container_type(Expr *f) {
    Type *t = f->field.object ? f->field.object->type : NULL;
    if (t && f->kind == EXPR_DEREF_FIELD && t->kind == TYPE_POINTER) t = t->pointer.pointee;
    return t;
}

/* Whether every value of `t` may sit at any address: alignment 1. A
 * conservative answer (false) only costs a rejected `&`. */
static bool type_align_one(CheckCtx *ctx, Type *t) {
    if (!t) return false;
    if (t->kind == TYPE_STUB && t->stub.name) {
        Symbol *s = resolve_type_symbol(ctx, t->stub.name);
        if (!s || !s->type) return false;
        t = s->type;
    }
    switch (t->kind) {
    case TYPE_INT8: case TYPE_UINT8: case TYPE_BOOL:
        return true;
    case TYPE_ENUM:
        return t->enu.repr && type_fixed_int_bits(t->enu.repr) == 8;
    case TYPE_STRUCT:
        return t->struc.is_packed ||
               (t->struc.bits_repr && type_fixed_int_bits(t->struc.bits_repr) == 8);
    case TYPE_FIXED_ARRAY:
        return type_align_one(ctx, t->fixed_array.elem);
    default:
        return false;
    }
}

/* Address-of `&x`.
 *
 * The produced pointer's const-ness tracks the writability of the
 * thing addressed, and its provenance tracks the storage class:
 *
 *   - immutable binding (let local/param, immutable global or
 *     module member)  -> const T*   (a read-only view: *pp = v would
 *     be reassignment, which the binding forbids, so the const
 *     pointer forecloses it)
 *   - mutable binding (let mut, anywhere)                -> T*
 *   - content address through a non-const path (p.field,
 *     t[i])                                              -> F*
 *   - content address through a const path (cp.field)   -> const F*
 *   - function binding (&f): its own C-fn-pointer rule (below)
 *
 * A whole binding's address is PROV_STATIC for a global or module
 * member and PROV_STACK for a local. A content address (&p.field,
 * &s[i], &(*p).f) points into whatever storage its lvalue path is
 * rooted in (the pointee of a pointer, the buffer of a slice, or
 * the binding itself), so it takes that storage's provenance
 * (lvalue_storage_prov): returnable through a pointer parameter
 * or into heap/static memory, rejected when rooted on the stack. */
static Type *check_address_of(CheckCtx *ctx, Expr *e, Type *ot) {
    Expr *operand = e->unary_prefix.operand;
    if ((operand->kind == EXPR_FIELD || operand->kind == EXPR_DEREF_FIELD) &&
        type_is_bits_struct(field_container_type(operand))) {
        diag_error(e->loc, "cannot take address of bit field '%s': it is bits of an "
            "integer, not an object; copy it to a local", operand->field.name);
        return poison(e);
    }
    if (facts_lvalue_in_packed(operand, NULL) && !type_align_one(ctx, ot)) {
        diag_error(e->loc, "cannot take address of '%s': it lies in a packed struct, so "
            "a %s* to it may be unaligned; copy it to a local",
            operand->field.name, type_name(ot));
        return poison(e);
    }
    /* Cannot take the address of an inline array field; use .ptr instead */
    if ((operand->kind == EXPR_FIELD || operand->kind == EXPR_DEREF_FIELD) &&
        operand->field.fixed_array_type) {
        diag_error(e->loc,
            "cannot take address of inline array field; use .ptr for the underlying pointer");
        return poison(e);
    }
    /* A slice's .ptr and .len change only together, by assigning the slice: a
     * pointer to one would be a way to change it alone. (A .len has no honest
     * pointer type either: it is stored at the --len-repr width.) The only
     * fields a slice has are these two. */
    if ((operand->kind == EXPR_FIELD || operand->kind == EXPR_DEREF_FIELD) &&
        operand->field.name) {
        Type *aot = operand->field.object->type;
        if (aot && aot->kind == TYPE_POINTER) aot = aot->pointer.pointee;
        if (aot && aot->kind == TYPE_SLICE) {
            diag_error(e->loc, "cannot take address of slice .%s; bind it to a local first",
                operand->field.name);
            return poison(e);
        }
    }
    /* A static function is a constant (its code, with no context), kept in one
     * place: its address is that constant's, wherever the name is used. */
    if (ot->kind == TYPE_FUNC && operand->kind != EXPR_FUNC && static_fn_of(ctx, operand)) {
        e->type = type_make_const(ctx->arena, type_pointer(ctx->arena, ot));
        e->prov = PROV_STATIC;
        return e->type;
    }
    if (!is_lvalue_expr(operand)) {
        diag_error(e->loc, "cannot take address of a value that is not stored anywhere; "
            "bind it to a local first");
        return poison(e);
    }
    /* Does the operand name a whole binding (an ident or a module
     * member), rather than a content sub-path? If so, record its
     * mutability and storage class. `is_mut`/`is_local` are stamped on
     * the ident by name resolution; a module member is an EXPR_FIELD
     * whose resolved_member is a DECL_LET. */
    bool is_binding = false, binding_mut = false, binding_static = false;
    if (operand->kind == EXPR_IDENT) {
        is_binding = true;
        binding_mut = operand->ident.is_mut;
        binding_static = !operand->ident.is_local;
    } else if (operand->kind == EXPR_FIELD && operand->field.resolved_member &&
               operand->field.resolved_member->decl &&
               operand->field.resolved_member->decl->kind == DECL_LET) {
        is_binding = true;
        binding_mut = operand->field.resolved_member->decl->let.is_mut;
        binding_static = true;   /* module members live in static storage */
    }
    bool make_const = false;
    if (is_binding && !binding_mut) {
        /* Read-only address-of an immutable binding yields const T*. */
        make_const = true;
    } else if (!is_binding && readonly_storage_root(operand)) {
        /* An address inside an immutable binding's own storage (a field,
         * an inline-array or tuple element), at any scope, grants what the
         * path grants: reading. */
        make_const = true;
    }
    /* An address reached through a const pointer/slice is a read-only
     * address, not an error: &cp.field yields const F*. A write through it
     * is rejected at the assignment (is_write_through_const_type). */
    if (is_write_through_const_type(operand)) {
        make_const = true;
    }
    Type *pt = type_pointer(ctx->arena, ot);
    if (make_const) pt = type_make_const(ctx->arena, pt);
    e->type = pt;
    if (is_binding)
        e->prov = binding_static ? PROV_STATIC
                                 : prov_stack_at(operand->ident.binding_loop_level);
    else
        e->prov = lvalue_storage_prov(operand);
    if (type_has_provenance(ot)) e->elem_prov = merge_prov(operand->prov, operand->elem_prov);
    return e->type;
}

/* A prefix operator: -, !, ~, dereference, or address-of. */
static Type *check_unary_prefix(CheckCtx *ctx, Expr *e) {
    /* Fold -literal before recursing so the range check sees the final value */
    if (e->unary_prefix.op == TOK_MINUS) {
        Expr *operand = e->unary_prefix.operand;
        if (operand->kind == EXPR_INT_LIT) {
            Type *lt = operand->int_lit.lit_type;
            /* Negate via two's complement: -(uint64_t)v */
            uint64_t val = -operand->int_lit.value;
            if (type_is_unsigned(lt)) {
                check_int_literal_range(val, lt, e->loc, false, true);
                return poison(e);
            }
            bool oor = operand->int_lit.out_of_range;
            bool negative = !operand->int_lit.negative;
            e->kind = EXPR_INT_LIT;
            e->int_lit.value = val;
            e->int_lit.lit_type = lt;
            e->int_lit.out_of_range = oor;
            e->int_lit.negative = negative;
            return check_expr(ctx, e);
        }
        if (operand->kind == EXPR_FLOAT_LIT) {
            double val = -operand->float_lit.value;
            Type *lt = operand->float_lit.lit_type;
            bool oor = operand->float_lit.out_of_range;
            bool uf  = operand->float_lit.underflow;
            e->kind = EXPR_FLOAT_LIT;
            e->float_lit.value = val;
            e->float_lit.lit_type = lt;
            e->float_lit.out_of_range = oor;
            e->float_lit.underflow = uf;
            return check_expr(ctx, e);
        }
    }
    Type *ot = check_expr(ctx, e->unary_prefix.operand);
    if (reject_unknown_value(ctx, e->unary_prefix.operand)) { return poison(e); }
    if (type_is_error(ot)) { return poison(e); }
    TokenKind op = e->unary_prefix.op;
    /* Unary minus and bitwise not on a type variable are checked per
     * instance (check_generic_unary) */
    if (ot->kind == TYPE_TYPE_VAR && (op == TOK_MINUS || op == TOK_TILDE)) {
        e->type = ot;
        return e->type;
    }
    if (op == TOK_MINUS || op == TOK_TILDE || op == TOK_BANG) {
        char *msg = unary_operand_error(op, ot);
        if (msg) {
            diag_error(e->loc, "%s", msg);
            free(msg);
            return poison(e);
        }
        e->type = op == TOK_BANG ? type_bool() : ot;
    } else if (op == TOK_AMP) {
        return check_address_of(ctx, e, ot);
    } else if (op == TOK_STAR) {
        /* Dereference: operand must be pointer */
        if (ot->kind != TYPE_POINTER) {
            diag_error(e->loc, "dereference requires pointer operand, got %s", type_name(ot));
            return poison(e);
        }
        e->type = ot->pointer.pointee;
        const Expr *p = e->unary_prefix.operand;
        if (prov_is_given(p->prov) && type_has_provenance(e->type)) {
            e->prov = prov_through(prov_with_known(p->prov, PROV_UNKNOWN));
            e->elem_prov = p->elem_prov;
        }
    } else {
        diag_error(e->loc, "unsupported unary operator");
        return poison(e);
    }
    return e->type;
}

/* A built-in function as a generic one, for its name used as a value:
 * `(x: 'a) -> hash(x)` or `(a: 'a, b: 'a) -> compare(a, b)`, checked. */
static Symbol *builtin_fn_sym(CheckCtx *ctx, BuiltinFn which) {
    if (ctx->builtin_fns[which]) return ctx->builtin_fns[which];
    Arena *a = ctx->arena;
    bool hash = which == BUILTIN_FN_HASH;
    static const char *const NAMES[] = { "a", "b" };
    int n = hash ? 1 : 2;
    const char *var = intern_cstr(ctx->intern, "'a");
    Type *tv = type_type_var(a, var), *ret = hash ? type_int64() : type_int32();
    Param *params = arena_alloc(a, sizeof *params * (size_t)n);
    Type **param_types = arena_alloc(a, sizeof *param_types * (size_t)n);
    Expr *uses[2];
    for (int i = 0; i < n; i++) {
        const char *name = intern_cstr(ctx->intern, NAMES[i]);
        params[i] = (Param){ .name = name, .codegen_name = local_c_name(a, name), .type = tv };
        param_types[i] = tv;
        uses[i] = arena_alloc(a, sizeof(Expr));
        *uses[i] = (Expr){ .kind = EXPR_IDENT, .type = tv };
        uses[i]->ident.name = name;
        uses[i]->ident.codegen_name = params[i].codegen_name;
        uses[i]->ident.is_local = true;
        uses[i]->ident.binding_kind = BIND_PARAM;
    }
    Expr *body = arena_alloc(a, sizeof *body);
    *body = (Expr){ .kind = hash ? EXPR_HASH : EXPR_BINARY, .type = ret };
    if (hash) {
        body->hash_expr.operand = uses[0];
    } else {
        body->binary.op = TOK_COMPARE;
        body->binary.left = uses[0];
        body->binary.right = uses[1];
    }
    Type *ft = arena_alloc(a, sizeof *ft);
    *ft = (Type){ .kind = TYPE_FUNC };
    ft->func.param_types = param_types;
    ft->func.param_count = n;
    ft->func.return_type = ret;
    Expr *fn = arena_alloc(a, sizeof *fn);
    *fn = (Expr){ .kind = EXPR_FUNC, .type = ft };
    fn->func.params = params;
    fn->func.param_count = n;
    fn->func.body = arena_dup(a, &body, 1, sizeof body);
    fn->func.body_count = 1;
    Decl *d = arena_alloc(a, sizeof *d);
    *d = (Decl){ .kind = DECL_LET };
    d->let.name = intern_cstr(ctx->intern, hash ? "hash" : "compare");
    d->let.codegen_name = hash ? "fc_hash_value" : "fc_compare_values";
    d->let.init = fn;
    d->let.is_generic = true;
    d->let.resolved_type = ft;
    Symbol *s = arena_alloc(a, sizeof *s);
    *s = (Symbol){ .name = d->let.name, .kind = DECL_LET, .decl = d, .type = ft,
                   .is_generic = true, .type_param_count = 1 };
    s->type_params = arena_dup(a, &var, 1, sizeof var);
    return ctx->builtin_fns[which] = s;
}

/* An identifier: a local binding (a capture when it crosses a lambda
 * boundary), else a member, import or global found by name resolution. */
static Type *check_ident(CheckCtx *ctx, Expr *e) {
    /* Already rewritten as a by-reference capture (a re-check). */
    if (e->ident.is_by_ref_capture && e->type) return e->type;
    if (is_wildcard_name(e->ident.name)) {
        diag_error(e->loc, "'_' binds nothing, so it cannot be read; "
                   "give the value a name to use it");
        return poison(e);
    }
    /* 1. Check local scope (stops at current module boundary) */
    const char *cg_name = NULL;
    bool is_mut = false;
    int boundary_crossings = 0;
    bool is_global_binding = false;
    SrcLoc local_def_loc = {0};
    bool local_is_param = false;
    Type *t = scope_lookup_capture(ctx->scope, e->ident.name,
        &cg_name, &is_mut, &boundary_crossings, &is_global_binding, &local_def_loc,
        &local_is_param);
    if (t) {
        /* What a loop over a sequence uses is the function's own, as in any
         * loop, though the body holds it as a closure does. */
        bool by_loop = boundary_crossings > 0 && captured_by_loops_only(ctx->scope, e->ident.name);
        bool foreign = boundary_crossings > 0 && !by_loop;
        if (boundary_crossings > 0) {
            /* A closure sees the variables around it themselves (spec:
             * "Closures & Capture"). A `let` cannot change, so a copy of it is the same
             * thing; a `let mut` is captured by reference: the context holds
             * its address and each use reads or writes through it. */
            bool by_ref = is_mut && !type_is_error(t);
            Type *cap_type = by_ref ? type_pointer(ctx->arena, t) : t;
            if (t->kind == TYPE_FUNC && seq_elem(t->func.return_type)) {
                LocalBinding *b = scope_find(ctx->scope, e->ident.name, true);
                if (b && b->named_fn && b->named_fn->func.is_seq) cap_type = seq_run_type(ctx, t);
            }
            /* Add capture to each lambda_ctx level, unless the name is a
             * static function's, which is a constant and not storage, or is
             * used only where it is never evaluated (a `%T` operand). */
            Expr *fn = by_ref ? NULL : scope_lookup_static_fn(ctx->scope, e->ident.name);
            if (fn) {
                e->ident.static_fn = fn;
                e->ident.is_outer_static_fn = true;
            }
            LambdaCtx *lc = fn || ctx->unevaluated_depth > 0
                          ? NULL : ctx->lambda_ctx;
            for (int bc = 0; bc < boundary_crossings && lc; bc++) {
                bool found = false;
                for (int j = 0; j < lc->count; j++) {
                    if (lc->entries[j].codegen_name == cg_name) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    /* Record what the captured value's provenance is here,
                     * at the one place the outer binding is in scope, so
                     * alloc(closure) can judge the context it promotes.
                     * A container whose elements are stack-derived counts
                     * as stack for that purpose. */
                    Provenance cprov = scope_lookup_prov(ctx->scope, e->ident.name);
                    if (!prov_is_stack(cprov) && type_has_provenance(t) &&
                        prov_is_stack(scope_lookup_elem_prov(ctx->scope, e->ident.name)))
                        cprov = PROV_STACK;
                    if (by_ref) cprov = PROV_STACK;   /* the variable's own address */
                    /* The outermost closure is created where the variable
                     * lives and takes its address; one nested in it copies
                     * the pointer its creator holds. */
                    Capture cap = { .name = e->ident.name,
                                    .codegen_name = cg_name,
                                    .type = cap_type,
                                    .prov = cprov,
                                    .by_ref = by_ref,
                                    .take_address = by_ref && bc == boundary_crossings - 1 };
                    DA_APPEND(lc->entries, lc->count, lc->cap, cap);
                }
                lc = lc->parent;
            }
        }
        /* Self-recursion: if this resolves to the self-binding of one of the
           enclosing lambdas (the one at depth boundary_crossings), record that the
           name was used so codegen materializes the self fat pointer. Covers a
           direct self-call (bc == 0) and a self-reference from a nested lambda
           (bc > 0, which is also a normal capture handled above). */
        if (ctx->unevaluated_depth == 0) {
            LambdaCtx *owner = ctx->lambda_ctx;
            for (int bc = 0; bc < boundary_crossings && owner; bc++)
                owner = owner->parent;
            if (owner && owner->self_codegen_name == cg_name)
                owner->self_referenced = true;
        }
        e->ident.codegen_name = cg_name;
        e->ident.is_local = !is_global_binding;
        e->ident.is_mut = is_mut;
        {
            LocalBinding *lb = scope_find(ctx->scope, e->ident.name, false);
            e->ident.is_capture = foreign;
            /* A captured copy lives in the closure's own call, so from
             * inside the closure it is storage of the whole call. */
            e->ident.binding_loop_level =
                boundary_crossings > 0 ? captured_copy_level(ctx->scope)
                : lb && !is_global_binding ? lb->decl_level : 0;
            e->ident.binding_kind = !lb ? BIND_LET : lb->is_param ? BIND_PARAM : lb->kind;
            lb = is_global_binding ? NULL : scope_find(ctx->scope, e->ident.name, true);
            e->ident.local_fn = lb ? lb->named_fn : NULL;
        }
        /* Record the binding's definition site for editor go-to-definition.
         * Only for block-locals (params, lets, for-vars, match bindings);
         * global bindings resolve through resolved_sym below. */
        if (!is_global_binding) {
            e->ident.resolved_local_loc = local_def_loc;
            e->ident.resolved_local_is_param = local_is_param;
        }
        /* For global-scope bindings (module-level or top-level lets),
         * look up the Symbol so EXPR_FIELD and EXPR_CALL can use it
         * without re-resolving.  Local bindings (parameters, block-scoped
         * lets) have resolved_sym = NULL. */
        if (is_global_binding) {
            /* Use kind-aware lookup: scope found a let binding, so look
             * for the DECL_LET symbol specifically.  This avoids returning
             * a struct symbol if a companion struct shares the name. */
            if (ctx->module_symtab)
                e->ident.resolved_sym = symtab_lookup_kind(ctx->module_symtab, e->ident.name, DECL_LET);
            if (!e->ident.resolved_sym)
                e->ident.resolved_sym = global_lookup_kind(ctx->symtab, e->ident.name, DECL_LET, ctx->current_ns);
        }
        e->type = t;
        e->prov = scope_lookup_prov(ctx->scope, e->ident.name);
        e->elem_prov = scope_lookup_elem_prov(ctx->scope, e->ident.name);
        Variable var = boundary_crossings > 0 ? find_variable(ctx->scope, cg_name) : (Variable){0};
        if (foreign && !e->ident.is_outer_static_fn) {
            e->prov = prov_of_value(ctx, var, false);
            e->elem_prov = prov_of_value(ctx, var, true);
        }
        /* A `let mut` used across a lambda boundary is the variable itself:
         * rewrite this use as `*ref`, where `ref` is the pointer the closure
         * captured. Both backends then see an ordinary pointer capture. A
         * use that is never evaluated captured nothing, and needs no rewrite:
         * its type is the variable's either way. */
        if (boundary_crossings > 0 && is_mut && !type_is_error(t) &&
            ctx->unevaluated_depth == 0) {
            Expr *ref = arena_alloc(ctx->arena, sizeof(Expr));
            *ref = *e;
            ref->type = type_pointer(ctx->arena, t);
            ref->prov = prov_of_variable(ctx, var);
            ref->elem_prov = PROV_UNKNOWN;
            ref->ident.is_mut = false;
            ref->ident.is_by_ref_capture = true;
            ref->ident.is_capture = foreign;
            Provenance vprov = e->prov, velem = e->elem_prov;
            SrcLoc loc = e->loc;
            memset(&e->unary_prefix, 0, sizeof e->unary_prefix);
            e->kind = EXPR_UNARY_PREFIX;
            e->loc = loc;
            e->unary_prefix.op = TOK_STAR;
            e->unary_prefix.operand = ref;
            e->type = t;
            e->prov = vprov;
            e->elem_prov = velem;
        }
        return t;
    }
    /* 2. Module members, imports and the global table (resolve_name), with
     * the companion half of a type/module pair found by its own kind's
     * lookup (companion_of). */
    Resolution r = resolve_name(ctx, e->ident.name, ANY_DECL_KIND);
    if (r.members || r.imports)
        return bind_resolved_symbol(ctx, e, r.sym,
                                    companion_of(ctx, r.sym, e->ident.name),
                                    r.imports != NULL);
    Symbol *sym = r.sym;
    if (!sym) {
        /* Built-in globals: stdin, stdout, stderr */
        const char *n = e->ident.name;
        if (n == intern_cstr(ctx->intern, "stdin") ||
            n == intern_cstr(ctx->intern, "stdout") ||
            n == intern_cstr(ctx->intern, "stderr")) {
            e->ident.is_std_stream = true;
            e->type = type_any_ptr();
            return e->type;
        }
        /* The heap, as an allocator: the zero value of that type. A name any
         * declaration hides, like the streams. */
        Type *al = n == intern_cstr(ctx->intern, "heap") ? allocator_type(ctx) : NULL;
        if (al) {
            e->kind = EXPR_DEFAULT;
            e->default_expr.target = al;
            e->type = al;
            return e->type;
        }
        BuiltinFn fn = n == intern_cstr(ctx->intern, "hash") ? BUILTIN_FN_HASH
                     : n == intern_cstr(ctx->intern, "compare") ? BUILTIN_FN_COMPARE
                     : BUILTIN_FN_NONE;
        if (fn) {       /* check_call rewrites a call of it */
            e->ident.builtin_fn = fn;
            e->ident.resolved_sym = builtin_fn_sym(ctx, fn);
            e->type = e->ident.resolved_sym->type;
            return e->type;
        }
        /* Check if a module or value with this name exists in a different
         * namespace */
        Symbol *other_ns = symtab_lookup_kind(ctx->symtab, e->ident.name, DECL_MODULE);
        Symbol *other_val = symtab_lookup_kind(ctx->symtab, e->ident.name, DECL_LET);
        if (other_ns) {
            diag_error(e->loc, "module '%s' is in a different namespace; use 'import' to access it",
                e->ident.name);
        } else if (other_val && other_val->ns_prefix) {
            const char *shown = ns_display(ctx->intern, other_val->ns_prefix);
            diag_error(e->loc, "'%s' is declared in namespace '%s::'; use "
                "'import %s from %s::' to access it", e->ident.name, shown,
                e->ident.name, shown);
        } else if (other_val && ctx->current_ns) {
            diag_error(e->loc, "'%s' is declared in global::, which code in "
                "a namespace cannot reach", e->ident.name);
        } else if (type_from_name(e->ident.name, (int)strlen(e->ident.name))) {
            /* A type name used where a value is expected, e.g. a tuple type
             * {i32, str} in expression position instead of a value, or a
             * slice literal element type without the [] { ... } body. */
            diag_error(e->loc, "'%s' is a type, not a value", e->ident.name);
        } else if (strcmp(n, "null") == 0 || strcmp(n, "NULL") == 0 ||
                   strcmp(n, "nullptr") == 0) {
            diag_error(e->loc, "FC has no '%s'; a pointer that may be absent is an option, "
                "T*?, empty as none(T*), and a null raw pointer is default(T*)", n);
        } else {
            diag_error(e->loc, "undefined name '%s'", e->ident.name);
        }
        return poison(e);
    }
    if (sym->kind == DECL_MODULE) {
        /* Modules resolve namespace-aware: prefer the same-namespace one. */
        sym = symtab_lookup_module(ctx->symtab, e->ident.name, ctx->current_ns);
        if (!sym) {
            diag_error(e->loc, "module '%s' is in a different namespace; use 'import' to access it",
                e->ident.name);
            return poison(e);
        }
    }
    /* A file-scope struct, union or enum may share its name with a module.
     * `global_lookup` returns whichever pass1 registered first, and modules
     * are collected before top-level types, so for a pair it returns the
     * module; bind_resolved_symbol then resolves to the type with the module
     * as its companion (the shape the member and import paths produce), so
     * `t.x` tries the module first and falls through to variant construction
     * on a miss (a name in both is an error, check_companion_clashes). */
    return bind_resolved_symbol(ctx, e, sym, companion_of(ctx, sym, e->ident.name), false);
}

/* The type a struct literal names: a module-qualified name ("module.type",
 * "a.b.type") through its route, setting *hidden to the part of it that is
 * private here, if any, else a struct in scope, else any symbol of that name
 * (for within-module struct references). NULL when nothing is found. */
static Symbol *struct_lit_symbol(CheckCtx *ctx, Expr *e, Symbol **hidden) {
    Symbol *sym = resolve_dotted_name_ex(ctx, e->struct_lit.type_name, hidden);
    if (!sym)
        sym = resolve_symbol_kind(ctx, e->struct_lit.type_name, DECL_STRUCT);
    if (!sym)
        sym = resolve_symbol(ctx, e->struct_lit.type_name);
    return sym;
}

/* A constant stored into a bit field must fit its bits: report one that does
 * not, and replace one that does by its literal, which needs no run-time
 * check (facts_bits_store_checked). A value only known at run time is
 * checked there (a guard). */
static void bits_check_constant(CheckCtx *ctx, const StructField *f, Expr **slot) {
    Type *ft = f ? f->type : NULL;
    Expr *value = *slot;
    if (!ft || !f->has_bits || ft->kind == TYPE_BOOL) return;
    int w = f->bit_hi - f->bit_lo, tw = type_fixed_int_bits(ft);
    if (tw == 0 || w >= tw || !may_fold_const(value)) return;
    bool reported;
    Expr *lit = fold_to_literal(ctx, value, false, &reported);
    ConstScalar cs;
    if (!lit || !const_read_scalar(lit, &cs)) return;
    bool sgn = type_is_signed(ft);
    int64_t lo = sgn ? -((int64_t)1 << (w - 1)) : 0;
    uint64_t hi = sgn ? ((uint64_t)1 << (w - 1)) - 1 : ((uint64_t)1 << w) - 1;
    bool neg = cs.is_signed && (int64_t)cs.val < 0;
    bool fits = neg ? (int64_t)cs.val >= lo : cs.val <= hi;
    if (fits) {
        *slot = const_make_int(ctx, ft, cs.val, value->loc);
        return;
    }
    if (neg)
        diag_error(value->loc, "value %lld does not fit the %d-bit field '%s' (%lld..%llu)",
            (long long)(int64_t)cs.val, w, f->name, (long long)lo, (unsigned long long)hi);
    else
        diag_error(value->loc, "value %llu does not fit the %d-bit field '%s' (%lld..%llu)",
            (unsigned long long)cs.val, w, f->name, (long long)lo, (unsigned long long)hi);
}

/* A struct literal: every field named once, each value checked against its
 * field type, and a generic struct instantiated from the values. */
static Type *check_struct_lit(CheckCtx *ctx, Expr *e) {
    if (e->type) return e->type;
    Symbol *hidden;
    Symbol *sym = struct_lit_symbol(ctx, e, &hidden);
    if (hidden) {
        report_private_member(e->loc, hidden);
        return poison(e);
    }
    if (!sym) {
        diag_error(e->loc, "unknown type '%s'", e->struct_lit.type_name);
        return poison(e);
    }
    e->struct_lit.resolved_sym = sym;
    if (sym->kind != DECL_STRUCT || !sym->type || sym->type->kind != TYPE_STRUCT) {
        diag_error(e->loc, "'%s' is not a struct type", e->struct_lit.type_name);
        return poison(e);
    }
    Type *st = sym->type;

    /* Reject duplicate field names. Last-wins would emit override-init C
     * that fails -Wextra, and a duplicate almost always indicates a typo. */
    for (int i = 0; i < e->struct_lit.field_count; i++) {
        for (int j = 0; j < i; j++) {
            if (e->struct_lit.fields[i].name == e->struct_lit.fields[j].name) {
                diag_error(e->loc, "duplicate field '%s' in struct literal '%s'",
                    e->struct_lit.fields[i].name, e->struct_lit.type_name);
                return poison(e);
            }
        }
    }

    /* Type-check each field init */
    bool field_error = false;
    for (int i = 0; i < e->struct_lit.field_count; i++) {
        FieldInit *fi = &e->struct_lit.fields[i];
        Type *declared = struct_field_type(st, fi->name);
        if (!declared) {
            diag_error(e->loc, "struct '%s' has no field '%s'",
                e->struct_lit.type_name, fi->name);
            field_error = true;
            continue;
        }
        Type *fval = check_operand(ctx, fi->value);
        if (type_is_error(fval)) { field_error = true; continue; }
        Type *expected = resolve_type(ctx, declared);
        if (type_contains_type_var(expected)) continue;
        if (expected->kind == TYPE_FIXED_ARRAY) {
            if (!fixed_array_copy_ok(fval, expected)) {
                report_fixed_array_copy(ctx->arena, fi->value->loc, fi->name, fval, expected);
                field_error = true;
            }
        } else if (type_eq(fval, expected)) {
            continue;
        } else if (type_can_widen(fval, expected)) {
            fi->value = wrap_widen(ctx, fi->value, expected);
        } else {
            char *hint = c_pointer_hint(fval, expected);
            diag_error(fi->value->loc, "field '%s': expected %s, got %s%s",
                fi->name, type_name(expected), type_name(fval), hint ? hint : "");
            free(hint);
            field_error = true;
        }
    }
    if (field_error) { return poison(e); }

    /* Generic struct instantiation: unify field types with provided values */
    if (sym->is_generic) {
        int ntp = sym->type_param_count;
        /* A field value inferred as void would bind a type variable to void
           and reach codegen as `void x;`. The non-generic path rejects this
           through the field's concrete type ("expected T, got void"), but a
           type-var field has no concrete type to compare against. Report it
           here at the literal, at the value itself. */
        for (int i = 0; i < e->struct_lit.field_count; i++) {
            FieldInit *fi = &e->struct_lit.fields[i];
            if (fi->value->type && fi->value->type->kind == TYPE_VOID) {
                diag_error(fi->value->loc, "field '%s' has no value (type void)", fi->name);
                return poison(e);
            }
            if (fi->value->type && fi->value->type->kind == TYPE_NEVER) {
                diag_error(fi->value->loc, "field '%s' has no value (type never): every "
                    "path through it diverges", fi->name);
                return poison(e);
            }
        }
        Type **bindings = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)ntp);
        memset(bindings, 0, sizeof(Type*) * (size_t)ntp);
        bool unify_err = false;
        /* In the order a call's arguments are matched in. */
        bool *anchored = arena_alloc(ctx->arena, sizeof(bool) * (size_t)(ntp + 1));
        int nf = e->struct_lit.field_count;
        MatchItem *items = arena_alloc(ctx->arena, sizeof(MatchItem) * (size_t)(nf + 1));
        for (int i = 0; i < nf; i++)
            items[i] = (MatchItem){ &e->struct_lit.fields[i].value,
                                    struct_field_type(st, e->struct_lit.fields[i].name) };
        for (int turn = 0; turn < MATCH_COUNT; turn++) {
            if (turn == MATCH_CONST_OPEN)
                bind_const_open(ctx, items, nf, sym->type_params, bindings, ntp);
            for (int k = 0; k < ntp; k++) anchored[k] = bindings[k] != NULL;
            for (int i = 0; i < nf; i++) {
                FieldInit *fi = &e->struct_lit.fields[i];
                Type *ft = items[i].type;
                if (match_turn(ft) != turn) continue;
                if (turn == MATCH_BARE &&
                    widen_to_anchor(ctx, &fi->value, ft, sym->type_params,
                                    bindings, anchored, ntp))
                    continue;
                if (turn == MATCH_FUNCTION &&
                    unify_function(ctx, &fi->value, ft, sym->type_params, bindings, ntp))
                    continue;
                if (unify(ctx->arena, ft, fi->value->type, sym->type_params, bindings, ntp))
                    continue;
                if (turn == MATCH_CONST_OPEN &&
                    widen_const_open(ctx, &fi->value, ft, sym->type_params, bindings, ntp))
                    continue;
                Type *shown = with_bindings_so_far(ctx, ft, sym->type_params, bindings, ntp);
                diag_error(fi->value->loc, "field '%s': expected %s, got %s", fi->name,
                    arena_sprintf(ctx->arena, "%s", type_name(shown)), type_name(fi->value->type));
                unify_err = true;
            }
        }
        if (unify_err) { return poison(e); }
        for (int i = 0; i < ntp; i++) {
            if (!bindings[i]) {
                diag_error(e->loc, "could not infer type variable %s", sym->type_params[i]);
                return poison(e);
            }
        }
        e->type = instantiate_aggregate(ctx, sym, sym->name, bindings, ntp, e->loc);
        if (type_is_error(e->type)) return poison(e);
    } else {
        e->type = st;
    }
    if (type_is_bits_struct(st))
        for (int i = 0; i < e->struct_lit.field_count; i++) {
            const StructField *f = facts_bits_field(st, e->struct_lit.fields[i].name);
            if (f) bits_check_constant(ctx, f, &e->struct_lit.fields[i].value);
        }
    /* The struct points into the stack if any field does. Its element
     * provenance summarizes what its fields hold one level deeper: a struct
     * holding a stack slice of heap blocks is itself stack (the slice is) but
     * the blocks stay freeable. */
    for (int i = 0; i < e->struct_lit.field_count; i++) {
        FieldInit *fi = &e->struct_lit.fields[i];
        ProvPair c;
        Type *carrier;
        if (!field_init_prov(struct_field_type(st, fi->name), fi->value, &c, &carrier))
            continue;
        if (prov_is_followed(c.prov)) e->prov = merge_prov(e->prov, c.prov);
        e->elem_prov = merge_prov(e->elem_prov, c.elem_prov);
    }
    return e->type;
}

Expr *find_plain_literal(Expr *e) {
    if (e->kind == EXPR_ARRAY_LIT) {
        if (e->array_lit.backing_of) return NULL;
        bool empty = e->array_lit.elem_count == 0 &&
                     e->array_lit.size_expr->kind == EXPR_INT_LIT &&
                     e->array_lit.size_expr->int_lit.value == 0;
        if (!e->array_lit.is_const && !empty) return e;
        for (int i = 0; i < e->array_lit.elem_count; i++) {
            Expr *f = find_plain_literal(e->array_lit.elems[i]);
            if (f) return f;
        }
    } else if (e->kind == EXPR_STRUCT_LIT) {
        for (int i = 0; i < e->struct_lit.field_count; i++) {
            Expr *v = e->struct_lit.fields[i].value;
            Type *ft = struct_field_type(e->type, e->struct_lit.fields[i].name);
            if (ft && ft->kind == TYPE_FIXED_ARRAY && v->kind == EXPR_ARRAY_LIT) {
                for (int j = 0; j < v->array_lit.elem_count; j++) {
                    Expr *f = find_plain_literal(v->array_lit.elems[j]);
                    if (f) return f;
                }
                continue;
            }
            Expr *f = find_plain_literal(v);
            if (f) return f;
        }
    } else if (e->kind == EXPR_TUPLE_LIT) {
        for (int i = 0; i < e->tuple_lit.elem_count; i++) {
            Expr *f = find_plain_literal(e->tuple_lit.elems[i]);
            if (f) return f;
        }
    } else if (e->kind == EXPR_CALL) {
        for (int i = 0; i < e->call.arg_count; i++) {
            Expr *f = find_plain_literal(e->call.args[i]);
            if (f) return f;
        }
    } else if (e->kind == EXPR_CAST) {
        return find_plain_literal(e->cast.operand);
    } else if (e->kind == EXPR_SOME) {
        return find_plain_literal(e->some_expr.value);
    } else if (e->kind == EXPR_OK && e->ok_expr.value) {
        return find_plain_literal(e->ok_expr.value);
    }
    return NULL;
}

/* A `const` slice literal, whose type and elements are checked: static
 * read-only data, wherever it is written (spec: "Read-only slice literals").
 * In a global's initializer the global's own fold judges the elements. In a
 * function they are folded here, once, into what is emitted as the function's
 * static data. */
static Type *check_const_array_lit(CheckCtx *ctx, Expr *e) {
    e->type = type_make_const(ctx->arena, e->type);
    e->prov = PROV_STATIC;
    e->elem_prov = PROV_STATIC;
    if (ctx->in_static_init) return e->type;
    e->array_lit.in_function = true;
    for (int i = 0; i < e->array_lit.elem_count; i++) {
        Expr *v = e->array_lit.elems[i];
        int errs = diag_error_count();
        Expr *folded = const_fold_expr(ctx, v);
        if (!folded || !is_const_expr(folded)) {
            if (diag_error_count() == errs) {
                const char *head = type_name(type_slice(ctx->arena, e->array_lit.elem_type));
                diag_error(v->loc, "a 'const' slice literal is static read-only data, so "
                    "each element is a constant expression; for values computed at run "
                    "time write '%s { ... }', which converts to '%s'", head,
                    type_name(e->type));
            }
            return poison(e);
        }
        Expr *plain = find_plain_literal(folded);
        if (plain) {
            diag_error(plain->loc, "in a function a plain slice literal is made on the "
                "stack, so a 'const' literal, which is static data, cannot refer to it; "
                "write '%s { ... }' here",
                type_name(type_make_const(ctx->arena,
                    type_slice(ctx->arena, plain->array_lit.elem_type))));
            return poison(e);
        }
        e->array_lit.elems[i] = folded;
    }
    return e->type;
}

/* A slice literal T[] { ... } that creates storage: its length (the written
 * `len` or the element count), which must be a compile-time constant, and its
 * elements against the element type. */
static Type *check_array_lit(CheckCtx *ctx, Expr *e) {
    /* The node is EXPR_ARRAY_LIT after its backing array, but the literal
     * yields a slice. The length expression must be an integer. */
    Type *size_type = check_expr(ctx, e->array_lit.size_expr);
    if (type_is_error(size_type)) return poison(e);
    if (!type_is_integer(size_type)) {
        diag_error(e->loc, "slice literal len must be an integer, got %s", type_name(size_type));
        return poison(e);
    }
    /* Length must be a compile-time constant (integer literal). A
     * constant expression that isn't a literal yet (E.count, i32.bits,
     * arithmetic over them) is folded first. */
    bool size_deferred = false;
    if (e->array_lit.size_expr->kind != EXPR_INT_LIT) {
        bool reported;
        Expr *folded = fold_to_literal(ctx, e->array_lit.size_expr, false, &reported);
        if (reported) return poison(e);
        if (folded) e->array_lit.size_expr = folded;
    }
    if (e->array_lit.size_expr->kind != EXPR_INT_LIT) {
        /* A size over const generic params can't fold at template time:
         * normalize it (folding any named-const subtrees) and defer the
         * value checks to per-instance validation. */
        if (expr_refs_const_param(e->array_lit.size_expr)) {
            Expr *norm = normalize_const_tree(ctx, e->array_lit.size_expr, CONST_SLOT_SIZE);
            if (!norm) {
                return poison(e);
            }
            e->array_lit.size_expr = norm;
            size_deferred = norm->kind != EXPR_INT_LIT;
        } else {
            diag_error(e->array_lit.size_expr->loc,
                "slice literal len must be a compile-time constant; a "
                "runtime-sized slice is alloc(T[] { len = n }) or "
                "alloca(T[] { len = n })");
            return poison(e);
        }
    }
    /* A statically-negative length is a compile error (spec: Slices &
     * Strings): the backing array would be dimensioned with the wrapped
     * u64 value, and a negative `len` defeats every later bounds check.
     * Zero is legal: `i32[] { }` is the empty-slice literal.
     * check_generic_array_size makes the same check per instance. */
    if (!size_deferred) {
        uint64_t raw = e->array_lit.size_expr->int_lit.value;
        Type *slt = e->array_lit.size_expr->int_lit.lit_type;
        bool unrepresentable = raw > (uint64_t) INT64_MAX && slt && !type_is_signed(slt);
        if (unrepresentable) {
            diag_error(e->array_lit.size_expr->loc,
                "slice literal length %" PRIu64 " is too large", raw);
            return poison(e);
        }
        char *msg = static_length_error("slice literal length", (int64_t)raw, false);
        if (msg) {
            diag_error(e->array_lit.size_expr->loc, "%s", msg);
            free(msg);
            return poison(e);
        }
    }
    /* An element list must have exactly `len` elements when both are
     * written (without a `len` the count is the length). The zero-initialized
     * form `{ len = n }` (elem_count == 0) has none. A short list would leave
     * elements uninitialized and an over-long one would write past the
     * backing buffer. */
    if (!size_deferred) {
        uint64_t declared_size = e->array_lit.size_expr->int_lit.value;
        if (e->array_lit.elem_count > 0 &&
            (uint64_t) e->array_lit.elem_count != declared_size) {
            diag_error(e->loc,
                "slice literal has %d element%s but its len is %" PRIu64,
                e->array_lit.elem_count,
                e->array_lit.elem_count == 1 ? "" : "s",
                declared_size);
            return poison(e);
        }
    }
    /* Type-check elements */
    Type *elem_type = resolve_type(ctx, e->array_lit.elem_type);
    e->array_lit.elem_type = elem_type;
    bool elem_error = false;
    for (int i = 0; i < e->array_lit.elem_count; i++) {
        Type *et = check_operand(ctx, e->array_lit.elems[i]);
        if (type_is_error(et)) { elem_error = true; continue; }
        /* The element type is written at the literal, so each element sits
           in an anchored position and widens as a struct-literal field
           does. A type-variable element type has nothing to widen toward
           (inside a generic body `'a` admits only `'a`), so the widen
           attempt is skipped there and a mismatch is reported. */
        if (!type_eq(et, elem_type)) {
            if (!type_contains_type_var(elem_type) && type_can_widen(et, elem_type)) {
                e->array_lit.elems[i] = wrap_widen(ctx, e->array_lit.elems[i], elem_type);
            } else {
                diag_error(e->array_lit.elems[i]->loc,
                    "slice literal element type mismatch: expected %s, got %s",
                    type_name(elem_type), type_name(et));
                elem_error = true;
            }
        }
    }
    if (elem_error) { return poison(e); }
    e->type = type_slice(ctx->arena, elem_type);
    if (e->array_lit.is_const) return check_const_array_lit(ctx, e);
    /* The backing array lives in the function frame, so the slice itself
     * is stack. What it holds is a separate question: `(const str)[] { "a", "b" }`
     * is a stack slice of static strings, and only the element provenance
     * decides whether a load out of it can dangle. */
    e->prov = prov_stack_at(ctx->scope->loop_level);   /* one backing per site */
    if (type_has_provenance(elem_type)) {
        for (int i = 0; i < e->array_lit.elem_count; i++)
            e->elem_prov = i == 0 ? e->array_lit.elems[i]->prov
                                  : merge_prov(e->elem_prov, e->array_lit.elems[i]->prov);
    }
    return e->type;
}

/* The type a function under definition has inside its own body, so the body
 * can call itself: its parameter types, and a TYPE_UNRESOLVED return type in
 * its own cell, returned in *placeholder. The caller patches that cell in place
 * once the body's type is known, so every recursive call site sees the result.
 * Arena-allocated: the function type keeps referring to the cell. */
static Type *recursive_fn_type(CheckCtx *ctx, Expr *fn, Type **placeholder) {
    int pc = fn->func.param_count;
    Type **ptypes = NULL;
    if (pc > 0) ptypes = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)pc);
    /* check_func resolves the parameter types again, in the function's own
     * kind context. A type that is wrong here keeps the form it resolved to,
     * which resolves to itself without a second report. */
    SrcLoc saved_loc = ctx->type_loc;
    for (int i = 0; i < pc; i++) {
        ctx->type_loc = fn->func.params[i].loc;
        int errs = diag_error_count();
        ptypes[i] = resolve_type(ctx, fn->func.params[i].type);
        if (diag_error_count() > errs) fn->func.params[i].type = ptypes[i];
    }
    ctx->type_loc = saved_loc;
    *placeholder = arena_alloc(ctx->arena, sizeof(Type));
    (*placeholder)->kind = TYPE_UNRESOLVED;
    Type *ft = arena_alloc(ctx->arena, sizeof(Type));
    ft->kind = TYPE_FUNC;
    ft->func.param_types = ptypes;
    ft->func.param_count = pc;
    ft->func.return_type = *placeholder;
    ft->func.type_params = fn->func.explicit_type_vars;
    ft->func.type_param_count = fn->func.explicit_type_var_count;
    return ft;
}

/* Check a `let` initializer, local or declared: its type, or poison after
 * reporting a type name written where a value belongs. */
static Type *check_let_init(CheckCtx *ctx, Expr *init) {
    Type *t = check_expr(ctx, init);
    if (expr_is_type_ref(init)) {
        diag_error(init->loc, "'%s' is a type, not a value", type_name(t));
        return type_error();
    }
    return t;
}

/* Whether a `let` named `name` may bind a value of type `t` (already checked,
 * not poison); reports at `loc` and returns false when not. A void value and an
 * expression every path of which diverges have nothing to bind. */
static bool bindable_type(Type *t, SrcLoc loc, const char *name) {
    switch (t->kind) {
    case TYPE_VOID:
        diag_error(loc, "cannot bind void expression to '%s'", name);
        return false;
    case TYPE_NEVER:
        diag_error(loc, "cannot bind '%s': every path through this expression "
            "diverges (returns, breaks, or continues), so it has no value", name);
        return false;
    default:
        return true;
    }
}

/* Does `e` hold the name *name anywhere? */
static bool names_ident(Expr *e, void *name) {
    return (e->kind == EXPR_IDENT && e->ident.name == *(const char **)name) ||
           expr_any_child(e, names_ident, name);
}

static void infer_local(CheckCtx *ctx, Expr *fn, const char *name, Type *cell);

/* The body of a function is checked, and its type is `t` (or poison): write its
 * return type into `cell`, which its recursive calls refer to. A cell that is
 * poison stays so: inference has reported it, and the type found now may be
 * built around the cell (`h` returns `h`, or `some(h)`), so that writing it
 * would make a type that contains itself. */
static void settle_recursive_ret(Type *t, Type *cell) {
    Type *ret = t->kind == TYPE_FUNC ? t->func.return_type : t;
    if (type_is_error(ret) && cell->kind == TYPE_UNRESOLVED) *cell = *ret;
    if (type_is_error(ret) || type_is_error(cell)) {
        /* After an error in the body, its uses still have the type inferred. */
        if (t->kind == TYPE_FUNC) t->func.return_type = cell;
        return;
    }
    if (type_is_unknown(ret)) return;   /* the enclosing inference goes on */
    *cell = *ret;
}

/* A local `let`: its initializer (with the binding visible inside a lambda
 * initializer, for recursion) and the new binding. */
static Type *check_let(CheckCtx *ctx, Expr *e) {
    if (e->type) return e->type;

    /* Assign the codegen name up front. A `let f = <lambda>` binding must have its
       name fixed before the init is checked so the lambda body can refer to it for
       self-recursion. */
    const char *cg = local_c_name(ctx->arena, e->let_expr.let_name);
    e->let_expr.codegen_name = cg;

    /* Self-recursion setup: when the init is a direct lambda and the binding is
       immutable, pre-register a partial function type (params known, return type a
       mutable placeholder cell) and hand it to the wrapped EXPR_FUNC via the
       pending-self channel so the body can call itself. The placeholder is patched
       in place after the body is checked, as check_decl_let does for top-level
       recursion. `let mut` lambdas are excluded: a mutable binding is neither
       capturable nor stable enough to refer to itself. */
    Type *self_placeholder = NULL;
    LetToFunc saved_handoff = ctx->pending;
    if (e->let_expr.let_init->kind == EXPR_FUNC && !e->let_expr.let_is_mut) {
        Type *ft = recursive_fn_type(ctx, e->let_expr.let_init, &self_placeholder);
        ctx->pending.self_name = e->let_expr.let_name;
        ctx->pending.self_codegen = cg;
        ctx->pending.self_type = ft;
        ctx->pending.self_loc = e->let_expr.let_name_loc;
        const char *name = e->let_expr.let_name;
        if (names_ident(e->let_expr.let_init, &name))
            infer_local(ctx, e->let_expr.let_init, name, self_placeholder);
    }

    Type *t = check_let_init(ctx, e->let_expr.let_init);

    /* EXPR_FUNC clears the hand-off when it takes it; restore it anyway so
       error paths and non-lambda inits leave it as they found it. */
    ctx->pending = saved_handoff;

    if (reject_unknown_value(ctx, e->let_expr.let_init)) t = type_error();
    if (type_is_error(t) || !bindable_type(t, e->loc, e->let_expr.let_name)) {
        /* Add binding with error type so subsequent uses don't cascade "undefined" */
        e->let_expr.let_type = type_error();
        scope_add(ctx->scope, e->let_expr.let_name, cg, type_error(), e->let_expr.let_is_mut,
                  e->let_expr.let_name_loc);
        e->type = type_void();
        return e->type;
    }

    /* Patch the placeholder return type in place so all recursive call sites (which
       captured the placeholder cell) observe the final inferred return type. */
    if (self_placeholder) settle_recursive_ret(t, self_placeholder);

    Expr *init = e->let_expr.let_init;
    e->let_expr.let_type = init->kind == EXPR_FUNC ? init->type : t;
    LocalBinding *b = scope_add(ctx->scope, e->let_expr.let_name, cg, t,
                                e->let_expr.let_is_mut, e->let_expr.let_name_loc);
    b->prov = init->prov;
    b->elem_prov = init->elem_prov;
    /* Mark binding as capturing if init is a lambda with captures, and record
     * the lambda itself so alloc(f) can promote its context through the name. */
    if (init->kind == EXPR_FUNC) {
        b->lambda_init = init;
        if (!e->let_expr.let_is_mut) b->named_fn = init;
    }
    /* An immutable binding to a static function stands for that function. */
    if (!e->let_expr.let_is_mut && t->kind == TYPE_FUNC)
        b->static_fn = (Expr *)static_fn_of(ctx, init);
    e->type = type_void();
    return e->type;
}

/* A for loop over a range or a slice, with its loop variable or
 * destructuring pattern. */
static Type *check_for(CheckCtx *ctx, Expr *e) {
    /* Type check the iterator/range */
    Type *iter_type = e->for_expr.range_end ? check_operand(ctx, e->for_expr.iter)
                                            : check_seq_source(ctx, e->for_expr.iter);
    Type *yielded = e->for_expr.range_end ? NULL : seq_elem(iter_type);
    if (yielded && !ctx->inferring) return check_seq_for(ctx, e, yielded);

    Scope *inner = scope_new(ctx->arena, ctx->scope);
    inner->loop_level++;                /* header bindings and body: per iteration */
    Scope *saved = ctx->scope;
    ctx->scope = inner;

    if (type_is_error(iter_type)) {
        /* Add loop binding(s) with error type so body can still be checked */
        if (e->for_expr.var_pattern)
            for_pattern_bind_error(ctx, e->for_expr.var_pattern);
        else
            scope_add(ctx->scope, e->for_expr.var, e->for_expr.var, type_error(), false,
                      e->for_expr.var_loc);
        if (e->for_expr.index_var)
            scope_add(ctx->scope, e->for_expr.index_var, e->for_expr.index_var, type_int64(), false,
                      e->for_expr.index_var_loc);
    } else if (e->for_expr.range_end) {
        /* Range iteration: for i in lo..hi */
        Type *end_type = check_operand(ctx, e->for_expr.range_end);
        if (e->for_expr.index_var) {
            diag_error(e->for_expr.index_var_loc,
                       "a range has no index; 'at' is for iterating a slice");
            scope_add(ctx->scope, e->for_expr.index_var, e->for_expr.index_var, type_error(), false,
                      e->for_expr.index_var_loc);
        }
        if (e->for_expr.var_pattern) {
            /* A range produces integers; there is nothing to destructure. */
            diag_error(e->loc, "cannot destructure a range element; ranges produce integers");
            for_pattern_bind_error(ctx, e->for_expr.var_pattern);
        } else if (type_is_error(end_type)) {
            scope_add(ctx->scope, e->for_expr.var, e->for_expr.var, type_error(), false,
                      e->for_expr.var_loc);
        } else if (!type_is_integer(iter_type) || !type_is_integer(end_type)) {
            diag_error(e->loc, "range bounds must be integer types");
            scope_add(ctx->scope, e->for_expr.var, e->for_expr.var, type_error(), false,
                      e->for_expr.var_loc);
        } else {
            /* Unify the endpoints by the widening rules. The common type
             * becomes the loop variable's type, and both endpoints are
             * widened to it so the emitted C loop variable, `<` test, and
             * `++` all share one type. Mixed pairs with no common type
             * (e.g. u32..i32, or any implicit isize/usize mix) are
             * rejected, as `+` and `<` would reject them. */
            Type *var_type = type_common_numeric(iter_type, end_type);
            if (!var_type) {
                diag_error(e->loc,
                    "range endpoints have incompatible types: %s and %s",
                    type_name(iter_type), type_name(end_type));
                var_type = type_error();
            } else {
                if (!type_eq(iter_type, var_type))
                    e->for_expr.iter = wrap_widen(ctx, e->for_expr.iter, var_type);
                if (!type_eq(end_type, var_type))
                    e->for_expr.range_end = wrap_widen(ctx, e->for_expr.range_end, var_type);
            }
            if (!e->for_expr.var_codegen_name)
                e->for_expr.var_codegen_name =
                    local_c_name(ctx->arena, e->for_expr.var);
            scope_add(ctx->scope, e->for_expr.var,
                e->for_expr.var_codegen_name, var_type, false,
                e->for_expr.var_loc);
        }
    } else {
        /* Collection iteration: for x in slice */
        if (iter_type->kind == TYPE_SLICE || yielded) {
            /* The element binding is a copy of a stored value, so it takes
             * the container's element provenance (not the backing's):
             * `for p in i32*[] { &a }` yields a stack pointer, while
             * iterating a stack slice of heap slices does not. */
            ProvPair saved_bind = ctx->bind_prov;
            /* Contents are tracked one level deep, so the element takes the
             * container's element tag for what it holds too (as indexing does). */
            ctx->bind_prov = (ProvPair){ prov_loaded(e->for_expr.iter->elem_prov),
                                         e->for_expr.iter->elem_prov };
            bind_for_element(ctx, e, yielded ? yielded : iter_type->slice.elem);
            ctx->bind_prov = saved_bind;
            if (e->for_expr.index_var) {
                if (!e->for_expr.index_codegen_name)
                    e->for_expr.index_codegen_name =
                        local_c_name(ctx->arena, e->for_expr.index_var);
                scope_add(ctx->scope, e->for_expr.index_var,
                    e->for_expr.index_codegen_name, type_int64(), false,
                    e->for_expr.index_var_loc);
            }
        } else {
            diag_error(e->loc, "for-in requires a slice, range or sequence, got %s", type_name(iter_type));
            if (e->for_expr.var_pattern)
                for_pattern_bind_error(ctx, e->for_expr.var_pattern);
            else
                scope_add(ctx->scope, e->for_expr.var, e->for_expr.var, type_error(), false,
                      e->for_expr.var_loc);
        }
    }
    /* The loop scope is fresh and holds nothing but the header's bindings,
     * so a repeated name in it is a collision: between two names inside a
     * destructuring pattern, or between the element and index vars
     * (`for a at a in s`), which no pattern walk would see. */
    check_dup_bindings(ctx->scope, 0, "for-loop header");
    for (int bi = 0; bi < ctx->scope->local_count; bi++)
        ctx->scope->locals[bi].kind = BIND_FOR;

    /* Save/set loop context for break checking */
    Type **saved_break = ctx->loop_break_type;
    ProvPair *saved_break_prov = ctx->loop_break_prov;
    bool saved_in_for = ctx->in_for;
    Type *break_type = NULL;
    ProvPair break_prov = PROV_PAIR_UNKNOWN;
    ctx->loop_break_type = &break_type;
    ctx->loop_break_prov = &break_prov;
    ctx->in_for = true;

    pretaint_loop_body(ctx, ctx->scope, e->for_expr.body, e->for_expr.body_count);
    check_block(ctx, e->for_expr.body, e->for_expr.body_count, /*tail_used=*/false);

    ctx->scope = saved;
    ctx->loop_break_type = saved_break;
    ctx->loop_break_prov = saved_break_prov;
    ctx->in_for = saved_in_for;

    e->type = type_void();
    return e->type;
}

/* A cast (T) x: which conversions are allowed between numeric, pointer,
 * enum and string types. */
static Type *check_cast(CheckCtx *ctx, Expr *e) {
    Type *from = check_expr(ctx, e->cast.operand);
    if (reject_unknown_value(ctx, e->cast.operand)) { return poison(e); }
    if (type_is_error(from)) { return poison(e); }
    Type *to = resolve_type(ctx, e->cast.target);
    e->cast.target = to;
    bool from_num = type_is_numeric(from);
    bool to_num = type_is_numeric(to);
    /* Enum to numeric is total: the value is its representation. Int to
     * enum is the one partial direction, and its only spelling is enum_of. */
    bool enum_out = (from->kind == TYPE_ENUM && to_num);
    if (to->kind == TYPE_ENUM) {
        diag_error(e->loc, "cannot cast %s to enum '%s'; the only "
            "integer->enum conversion is enum_of(%s, x), returning %s?",
            type_name(from), type_name(to), type_name(to), type_name(to));
        return poison(e);
    }
    /* A C function pointer casts to and from any* and other C function
     * pointers, as the pointer it is, but never to a T*: it points at code. */
    bool from_ptr = option_inner_is_null_sentinel(from);
    bool to_ptr = option_inner_is_null_sentinel(to);
    bool code_as_data = (from->kind == TYPE_C_FUNC && to->kind == TYPE_POINTER) ||
                        (from->kind == TYPE_POINTER && to->kind == TYPE_C_FUNC);
    bool from_int = type_is_integer(from);
    bool to_int = type_is_integer(to);
    /* Pointer<->integer conversions are restricted to the pointer-width
     * integer types (usize/isize). A fixed-width int (i32/u64/...) does
     * not match the target's pointer width, so the cast is both lossy on
     * some targets and a -Wpointer-to-int-cast / -Wint-to-pointer-cast
     * failure in C. For the same reason FC never widens implicitly to or
     * from usize/isize (their width is target-defined). */
    bool from_ptrwidth_int = (from->kind == TYPE_USIZE || from->kind == TYPE_ISIZE);
    bool to_ptrwidth_int = (to->kind == TYPE_USIZE || to->kind == TYPE_ISIZE);
    bool bool_to_num = (from->kind == TYPE_BOOL && to_num);
    bool str_to_cstr = (is_str_type(from) && is_cstr_type(to));
    bool cstr_to_str = (is_cstr_type(from) && is_str_type(to));
    bool const_change_slice = (from->kind == TYPE_SLICE && to->kind == TYPE_SLICE &&
        type_eq_ignore_const(from, to));
    /* An identity cast (same type) is a no-op, allowed for the scalar types
     * C can cast to (numeric, pointer, bool). A struct or union cannot be
     * cast in C, so it stays rejected; a slice to the same slice type is the
     * const-change cast above, of which the identical case is one. */
    bool same_type = type_eq(from, to) &&
        (from_num || from_ptr || from->kind == TYPE_BOOL);
    /* A static function to its C function pointer: the implicit conversion,
     * spelled out. */
    bool fn_to_c = type_c_func_of(from, to);
    if (fn_to_c && !static_fn_of(ctx, e->cast.operand)) {
        report_no_c_pointer(e->loc, e->cast.operand);
        return poison(e);
    }
    /* A pointer<->integer cast through a fixed-width int gets a targeted
     * diagnostic pointing to the pointer-width types, rather than the
     * generic "invalid cast" below. */
    if ((from_ptr && to_int && !to_ptrwidth_int) ||
        (from_int && !from_ptrwidth_int && to_ptr)) {
        diag_error(e->loc,
            "pointer<->integer cast must go through usize/isize (the "
            "pointer-width integer types), not %s; chain through "
            "(usize)/(isize) to convert width",
            type_name(from_ptr ? to : from));
        return poison(e);
    }
    /* Allowed: identity, numeric <-> numeric, bool -> numeric (0/1),
     * pointer <-> pointer, pointer <-> usize/isize, str <-> cstr, slice
     * const cast, and any widening that keeps the bits. Not allowed: numeric -> bool (ambiguous: != 0, or 0/1?). */
    if (!(same_type || (from_num && to_num) || enum_out || bool_to_num ||
          (from_ptr && to_ptr && !code_as_data) || fn_to_c ||
          (from_ptr && to_ptrwidth_int) || (from_ptrwidth_int && to_ptr) ||
          str_to_cstr || cstr_to_str || const_change_slice ||
          type_widen_repr_preserving(from, to))) {
        char *hint = c_pointer_hint(from, to);
        diag_error(e->loc, "invalid cast from %s to %s%s", type_name(from), type_name(to),
                   hint ? hint : "");
        free(hint);
        return poison(e);
    }
    /* A str-to-cstr cast is rejected: the conversion is a copy, which needs
     * storage a cast cannot name. The c"..." interpolation builds it, in the
     * home its wrapping gives it. */
    if (str_to_cstr) {
        if (e->cast.operand->kind == EXPR_STRING_LIT)
            diag_error(e->loc,
                "use a c\"...\" literal for a null-terminated string constant "
                "instead of casting with (cstr)");
        else {
            const char *nm = e->cast.operand->kind == EXPR_IDENT
                ? e->cast.operand->ident.name : "...";
            diag_error(e->loc,
                "a (cstr) cast cannot copy a str, which needs storage; build the "
                "copy with c\"%%.Ns{%s}\" (a stack buffer of at most N bytes), "
                "alloca(c\"%%s{%s}\") (the dynamic stack) or alloc(c\"%%s{%s}\")! "
                "(the heap)", nm, nm, nm);
        }
        return poison(e);
    }
    e->type = to;
    /* cstr-to-str wraps the same bytes with a strlen */
    if (cstr_to_str) {
        inherit_prov(e, e->cast.operand);   /* the same bytes */
        if (from->is_const && is_str_type(to)) {
            Type *ct = type_make_const(ctx->arena, to);
            e->type = ct;
        }
    } else if (type_has_provenance(to)) {
        inherit_prov(e, e->cast.operand);   /* pointer casts preserve provenance */
    }
    return e->type;
}

/* How a program keeps `value`, of type `vt` and about to outlive the stack
 * storage it refers to: on the heap, where alloc builds a literal and
 * alloc_copy copies what exists already. */
static const char *heap_advice(Expr *value, Type *vt) {
    while (value->kind == EXPR_CAST && value->cast.implicit) value = value->cast.operand;
    if (vt->kind == TYPE_SLICE || vt->kind == TYPE_FUNC || is_cstr_type(vt)) {
        if (alloc_builds(value)) return "build it on the heap with alloc(...)";
        return is_cstr_type(vt) ? "make a heap copy with alloc(c\"%s{...}\")"
                                : "copy it to the heap with alloc_copy(...)";
    }
    return is_pointer_value(vt)
        ? "copy what it points at to the heap with alloc_copy(...)"
        : "copy what it refers to to the heap with alloc_copy(...)";
}

/* The same for one stored in memory the caller passed in (lend_frame). */
static const char *lend_advice(Expr *value, Type *vt) {
    const Expr *lv = written_address(value);
    if (lv && in_captured_copy(lv))
        return "a closure has a copy of a 'let' it captured; declare it with 'let mut' to take "
               "the address of the variable itself";
    if (!is_pointer_value(vt) || is_cstr_type(vt) || lv) return heap_advice(value, vt);
    return "if this function takes it out again before it returns, write the address here, as "
           "&x; if not, copy what it points at to the heap with alloc_copy(...)";
}

/* A value whose storage lives for one loop iteration, stored where it would
 * outlive it. */
static void report_iteration_escape(SrcLoc loc, Expr *value, Type *vt) {
    if (vt->kind == TYPE_FUNC)
        diag_error(loc, "cannot keep a capturing closure past the loop iteration "
            "that made it: its context is reused on every iteration; call it "
            "within the iteration, or %s", heap_advice(value, vt));
    else
        diag_error(loc, "cannot keep %s past the loop iteration that made it: "
            "its storage is reused on every iteration; use it within the "
            "iteration, or %s",
            value->kind == EXPR_UNARY_PREFIX && value->unary_prefix.op == TOK_AMP
                ? "the address of a variable declared in the loop"
                : type_name(vt), heap_advice(value, vt));
}

/* Whether `value`, which a `break` leaves the loop around it with, points into
 * what an iteration of that loop made, which lasts no longer than the iteration. */
static bool break_keeps_iteration(CheckCtx *ctx, const Expr *value) {
    int body = ctx->scope->loop_level;
    return (type_has_provenance(value->type) && prov_loop_level(value->prov) >= body) ||
           (type_holds_provenance(value->type) && prov_loop_level(value->elem_prov) >= body &&
            !prov_is_fresh(value->elem_prov));
}

/* An assignment: the target must be writable through its whole path, and
 * the value may not escape a stack address into longer-lived storage. */
static Type *check_assign(CheckCtx *ctx, Expr *e) {
    Type *lt = check_expr(ctx, e->assign.target);
    Type *vt = check_operand(ctx, e->assign.value);
    if (type_is_error(lt) || type_is_error(vt)) {
        e->type = type_void();
        return e->type;
    }
    /* A slice's, option's or result's built-in members are read-only. */
    if (e->assign.target->kind == EXPR_FIELD) {
        Type *ot = e->assign.target->field.object->type;
        const char *name = e->assign.target->field.name;
        if (ot && type_builtin_member_type(ctx->arena, ot, name)) {
            diag_error(e->loc, "cannot assign to %s .%s field",
                       ot->kind == TYPE_SLICE ? "slice"
                       : ot->kind == TYPE_OPTION ? "option" : "result", name);
            e->type = type_void();
            return e->type;
        }
    }
    /* A write into a read-only binding's own bytes: a reassignment of the
     * name, or a write to a field or element stored in it. A constant has its
     * own wording, whichever way it is named. A `let` bound to a function, and
     * a standard stream, are read-only names with no storage for the walker. */
    Expr *target0 = e->assign.target;
    bool whole = target0->kind == EXPR_IDENT || ro_const_sym(target0);
    Expr *ro_root = readonly_storage_root(target0);
    Symbol *ro_const = ro_root ? ro_const_sym(ro_root) : NULL;
    Symbol *tsym = expr_symbol(target0);
    if (tsym && tsym->kind == DECL_EXTERN) {
        diag_error(e->loc, "cannot change '%s': it is an extern %s, which C owns",
            tsym->name, tsym->type && tsym->type->kind == TYPE_FUNC
                ? "function" : "constant");
        ro_root = target0;    /* reported */
    } else if (ro_const)
        report_constant_write(e->loc, ro_const->name, whole);
    else if (ro_root)
        report_readonly_binding_write(e->loc, ro_root, whole);
    else if (target0->kind == EXPR_IDENT && target0->ident.is_std_stream)
        diag_error(e->loc, "cannot change '%s': the standard streams are read-only",
            target0->ident.name);
    else if (target0->kind == EXPR_IDENT && !target0->ident.is_mut)
        diag_error(e->loc, "cannot change '%s': it is declared with 'let', so its "
            "value is read-only; declare it with 'let mut'", target0->ident.name);
    else if (!is_lvalue_expr(target0)) {
        diag_error(e->loc, "cannot assign to a value that is not stored anywhere; "
            "the left side is a variable, or a field, element or dereference");
        e->type = type_void();
        return e->type;
    }
    /* Reject self-assignment (x = x); it is always a no-op */
    const Expr *to = captured_variable(e->assign.target), *from = captured_variable(e->assign.value);
    if (to->kind == EXPR_IDENT && from->kind == EXPR_IDENT && to->ident.name == from->ident.name)
        diag_error(e->loc, "self-assignment of '%s' has no effect", to->ident.name);
    Expr *target = e->assign.target;
    Type *fixed = (target->kind == EXPR_FIELD || target->kind == EXPR_DEREF_FIELD)
        ? target->field.fixed_array_type : NULL;
    if (fixed) {
        if (!fixed_array_copy_ok(vt, fixed))
            report_fixed_array_copy(ctx->arena, e->loc, target->field.name, vt, fixed);
    } else if (!type_eq(lt, vt)) {
        if (type_can_widen(vt, lt)) {
            e->assign.value = wrap_widen(ctx, e->assign.value, lt);
        } else {
            char *hint = c_pointer_hint(vt, lt);
            diag_error(e->loc, "assignment type mismatch: %s vs %s%s", type_name(lt),
                       type_name(vt), hint ? hint : "");
            free(hint);
        }
    }
    if (target->kind == EXPR_FIELD || target->kind == EXPR_DEREF_FIELD) {
        const StructField *bf = facts_bits_field(field_container_type(target),
                                                 target->field.name);
        if (bf) bits_check_constant(ctx, bf, &e->assign.value);
    }
    /* A write through a const reference (a read-only root was reported
     * above, with the binding's own wording). */
    if (!ro_root && is_write_through_const_type(e->assign.target)) {
        diag_error(e->loc, "cannot assign through const pointer/slice");
    }
    /* What the store leaves in the target: the value, or, for an inline-array
     * field, a copy of the elements, which keeps nothing of the storage they
     * came from. `carrier` is the type of what is stored. */
    ProvPair stored = prov_of(e->assign.value);
    Type *carrier = vt;
    bool carries = fixed ? field_init_prov(fixed, e->assign.value, &stored, &carrier)
                         : type_has_provenance(vt);
    if (carries) {
        Stored v = { .from = e->assign.value, .v = stored,
                     .whole = target->kind != EXPR_IDENT && captured_variable(target) != target,
                     .lent = is_lent_address(e->assign.value) };
        Provenance dest = lvalue_storage_prov(target);
        bool global = target->kind == EXPR_IDENT && !target->ident.is_local, ok = true;
        if (global && prov_is_stack(stored.prov)) {
            diag_error(e->loc, "cannot store stack-allocated %s in global '%s'",
                type_name(carrier), target->ident.name);
            ok = false;
        } else if (!global)
            ok = check_store(ctx, e->loc, NULL, &v, carrier, dest,
                             target->kind == EXPR_FIELD || target->kind == EXPR_DEREF_FIELD
                             ? "struct field" : "memory");
        if (ok && prov_is_stack(stored.prov)) {
            const Expr *root = target;
            while (root->kind == EXPR_FIELD || root->kind == EXPR_GUARD)
                root = root->kind == EXPR_FIELD ? root->field.object : root->guard.body;
            if (root->kind != EXPR_IDENT) note_frame_link(ctx);
        }
        if (ok && (global || target->kind != EXPR_IDENT)) note_store(ctx, e->loc, dest, &v);
    }
    /* Later reads of the binding written to see what it now holds. */
    if (carries) taint_stored_binding(ctx, target, stored);
    e->type = type_void();
    return e->type;
}

/* An interpolated string: each segment's operand against its conversion and
 * modifiers, and whether the whole string has a compile-time size. */
static Type *check_interp_string(CheckCtx *ctx, Expr *e) {
    bool any_seg_err = false;
    for (int i = 0; i < e->interp_string.segment_count; i++) {
        InterpSegment *seg = &e->interp_string.segments[i];
        if (seg->is_literal) continue;

        /* A field width or precision must be representable as a C `int` on
         * every target FC compiles to (INTERP_MAX_FIELD = 32767, C11's
         * guaranteed `int` range). Larger digit strings would wrap silently:
         * %4294967297d would lose its width and %.4294967297s would clip a
         * string to one byte. The cap also keeps a single segment from
         * demanding an unreasonable hoisted buffer. */
        InterpSpec spec;
        interp_seg_spec(seg, &spec);
        if (spec.width > INTERP_MAX_FIELD || spec.precision > INTERP_MAX_FIELD) {
            diag_error(seg->expr->loc,
                "format %s in %%%.*s exceeds the maximum of %d: a field width "
                "and precision are passed to C as int, whose range is only "
                "guaranteed to 16 bits",
                spec.width > INTERP_MAX_FIELD ? "width" : "precision",
                seg->text_length, seg->text, INTERP_MAX_FIELD);
            any_seg_err = true;
            /* Fall through: the operand still gets type-checked, so its own
             * mismatch (and the LSP's overlays) don't hinge on the width. */
        }

        /* `%T` reflects the expression's type at compile time and never emits
         * it as a value, so allow a generic function name here. */
        if (seg->conversion == 'T') {
            ctx->in_reflection_position = true;
            ctx->unevaluated_depth++;
        }
        Type *et = check_operand(ctx, seg->expr);
        if (seg->conversion == 'T') ctx->unevaluated_depth--;
        if (type_is_error(et)) { any_seg_err = true; continue; }
        et = resolve_type(ctx, et);

        char conv = seg->conversion;
        InterpConvClass cls;
        if (!interp_conv_class(conv, &cls))   /* the lexer admits only these */
            diag_fatal(seg->expr->loc, "internal: unknown format conversion '%c'", conv);
        bool ok = false;
        switch (cls) {
        case CONV_INTEGER:
            ok = type_is_integer(et);
            if (!ok) diag_error(seg->expr->loc,
                "format specifier %%%c expects integer type, got %s",
                conv, type_name(et));
            break;
        case CONV_FLOAT:
            ok = (et->kind == TYPE_FLOAT32 || et->kind == TYPE_FLOAT64);
            if (!ok) diag_error(seg->expr->loc,
                "format specifier %%%c expects float type, got %s",
                conv, type_name(et));
            break;
        case CONV_STRING:
            ok = (is_str_type(et) || is_cstr_type(et));
            if (!ok) diag_error(seg->expr->loc,
                "format specifier %%s expects str or cstr, got %s",
                type_name(et));
            break;
        case CONV_CHAR:
            ok = et->kind == TYPE_UINT8;
            if (!ok) diag_error(seg->expr->loc,
                "format specifier %%c expects char, got %s",
                type_name(et));
            break;
        case CONV_POINTER:
            ok = (et->kind == TYPE_POINTER || et->kind == TYPE_ANY_PTR);
            if (!ok) diag_error(seg->expr->loc,
                "format specifier %%p expects pointer type, got %s",
                type_name(et));
            break;
        case CONV_TYPE_NAME:
            /* %T accepts any type and emits its compile-time name */
            ok = true;
            break;
        }
        /* Only once the conversion suits the operand: the modifier rules are
         * stated per conversion, and `%d{"s"}` is one mistake, not two. */
        if (ok) check_interp_spec_mods(seg, et);
    }
    /* A runtime-sized interpolation (a %s/cstr segment with no precision) has a
     * buffer whose size isn't known until execution; evaluating it in a loop
     * would grow the frame each iteration. Reject it unless it has explicit
     * storage (a precision makes its size constant; alloc/alloca wrap it). */
    if (!any_seg_err && !e->interp_string.wrapped && interp_is_runtime_sized(e)) {
        diag_error(e->loc,
            "unbounded string interpolation: a %%s segment has no compile-time "
            "size; add a precision (e.g. %%.64s), or wrap the string in "
            "alloc(...)! (heap) or alloca(...) (dynamic stack)");
    }
    if (e->interp_string.is_cstr) {
        e->type = type_pointer(ctx->arena, type_uint8());
        e->prov = prov_stack_at(ctx->scope->loop_level);   /* one buffer per site */
    } else {
        e->type = type_str();
        e->prov = prov_stack_at(ctx->scope->loop_level);
    }
    return e->type;
}

/* A binary operator: arithmetic, comparison, logic, or pointer arithmetic. */
static Type *check_binary(CheckCtx *ctx, Expr *e) {
    Type *lt = check_expr(ctx, e->binary.left);
    Type *rt = check_expr(ctx, e->binary.right);
    if (reject_unknown_value(ctx, e->binary.left) ||
        reject_unknown_value(ctx, e->binary.right)) {
        return poison(e);
    }
    if (type_is_error(lt) || type_is_error(rt)) { return poison(e); }
    TokenKind op = e->binary.op;
    /* The type the operator gives whatever its operands are, if it has one. */
    bool yields_bool = op == TOK_EQEQ || op == TOK_BANGEQ || op == TOK_LT ||
                       op == TOK_GT || op == TOK_LTEQ || op == TOK_GTEQ ||
                       op == TOK_AMPAMP || op == TOK_PIPEPIPE;
    Type *fixed = yields_bool ? type_bool() : op == TOK_COMPARE ? type_int32() : NULL;

    /* An operand of type-variable type is validated per instance
     * (validate_generic_expr). 'a op 'b is rejected: with widening, the
     * result type can't be determined. 'a op 'a and concrete op 'a are
     * fine. */
    if (lt->kind == TYPE_TYPE_VAR || rt->kind == TYPE_TYPE_VAR) {
        if (lt->kind == TYPE_TYPE_VAR && rt->kind == TYPE_TYPE_VAR &&
            lt->type_var.name != rt->type_var.name) {
            diag_error(e->loc,
                "binary operator on different type variables %s and %s",
                type_name(lt), type_name(rt));
            return poison(e);
        }
        /* Arithmetic and bitwise operators give the type variable's type */
        e->type = fixed ? fixed : lt->kind == TYPE_TYPE_VAR ? lt : rt;
        return e->type;
    }

    if (op == TOK_PLUS || op == TOK_MINUS) {
        /* ptr + int and ptr - int: same pointer type, offset by N elements. */
        if (lt->kind == TYPE_POINTER && type_is_integer(rt)) {
            e->type = lt;
            inherit_prov(e, e->binary.left);   /* the same buffer */
            return e->type;
        }
        /* int + ptr (addition only): the pointer type. */
        if (op == TOK_PLUS && type_is_integer(lt) && rt->kind == TYPE_POINTER) {
            e->type = rt;
            inherit_prov(e, e->binary.right);
            return e->type;
        }
        /* ptr - ptr of matching types: an isize element count (C ptrdiff_t).
         * Whether both point into the same buffer is not checked. */
        if (op == TOK_MINUS && lt->kind == TYPE_POINTER && rt->kind == TYPE_POINTER) {
            if (!type_eq(lt, rt)) {
                diag_error(e->loc, "pointer difference requires matching pointer types, got %s and %s",
                    type_name(lt), type_name(rt));
                return poison(e);
            }
            e->type = type_isize();
            return e->type;
        }
    }

    char *err = binary_operand_error(ctx->symtab, ctx->arena, op, lt, rt);
    if (err) {
        diag_error(e->loc, "%s", err);
        free(err);
        return poison(e);
    }
    /* Numeric operands of different types widen to their common type. A
     * shift keeps its operands as they are: the result has the left
     * operand's type. */
    if (!type_eq(lt, rt) && op != TOK_LTLT && op != TOK_GTGT) {
        Type *common = type_common_numeric(lt, rt);
        if (!type_eq(lt, common)) e->binary.left = wrap_widen(ctx, e->binary.left, common);
        if (!type_eq(rt, common)) e->binary.right = wrap_widen(ctx, e->binary.right, common);
        lt = rt = common;
    }
    e->type = fixed ? fixed : lt;
    return e->type;
}

/* `x[i]`, of a slice, a pointer or a tuple. */
static Type *check_index(CheckCtx *ctx, Expr *e) {
    Type *obj_type = check_expr(ctx, e->index.object);
    Type *idx_type = check_expr(ctx, e->index.index);
    if (reject_unknown_value(ctx, e->index.object) ||
        reject_unknown_value(ctx, e->index.index)) { return poison(e); }
    if (type_is_error(obj_type) || type_is_error(idx_type)) { return poison(e); }

    /* Tuple indexing: the index must be an integer literal in [0, N),
     * because with heterogeneous elements a runtime index has no single
     * type. The bound is proven here, so no bounds check is emitted. */
    if (obj_type->kind == TYPE_STRUCT && obj_type->struc.is_tuple) {
        Expr *ix = e->index.index;
        if (ix->kind != EXPR_INT_LIT) {
            diag_error(e->loc, "tuple index must be an integer literal");
            return poison(e);
        }
        /* A negated literal (e.g. -1) folds to a large unsigned value; report
         * it as negative rather than as a huge out-of-range index. */
        if (ix->int_lit.lit_type && type_is_signed(ix->int_lit.lit_type) &&
            (int64_t)ix->int_lit.value < 0) {
            diag_error(e->loc, "tuple index cannot be negative");
            return poison(e);
        }
        uint64_t idx = ix->int_lit.value;
        if (ix->int_lit.out_of_range ||
            idx >= (uint64_t)obj_type->struc.field_count) {
            diag_error(e->loc, "tuple index %llu is out of range for %s (has %d elements)",
                (unsigned long long)idx, type_name(obj_type), obj_type->struc.field_count);
            return poison(e);
        }
        e->type = obj_type->struc.fields[(int)idx].type;
        if (type_has_provenance(e->type))
            inherit_prov(e, e->index.object);
        return e->type;
    }

    /* An enum value indexes directly by its underlying value (dir.dx[d]).
     * This is the one implicit use of the underlying value: an index has
     * no second operand and no literal to compare the enum against, so
     * the reading is unambiguous. */
    if (!type_is_integer(idx_type) && idx_type->kind != TYPE_ENUM) {
        diag_error(e->loc, "index must be integer, got %s", type_name(idx_type));
        return poison(e);
    }

    if (obj_type->kind == TYPE_SLICE) {
        e->type = obj_type->slice.elem;
        /* A load yields the stored value, whose provenance is the
         * container's element provenance, not the backing store's. A heap
         * slice kept in a stack slice stays freeable; a stack pointer kept
         * in one stays un-returnable. */
        if (type_has_provenance(e->type)) {
            e->prov = prov_loaded(e->index.object->elem_prov);
            /* Contents are tracked one level deep, so a container loaded
             * out of another takes its holder's element tag as its own;
             * otherwise `outer[0][0]` would lose what `outer[0]` reports. */
            e->elem_prov = e->index.object->elem_prov;
        }
        return e->type;
    }
    if (obj_type->kind == TYPE_POINTER) {
        e->type = obj_type->pointer.pointee;
        if (type_has_provenance(e->type))
            e->prov = prov_through(e->index.object->prov);
        return e->type;
    }
    diag_error(e->loc, "indexing requires slice or pointer, got %s", type_name(obj_type));
    return poison(e);
}

/* A slice over raw parts: `T[] { ptr = expr, len = expr }`. */
static Type *check_slice_lit(CheckCtx *ctx, Expr *e) {
    Type *elem_type = resolve_type(ctx, e->slice_lit.elem_type);
    e->slice_lit.elem_type = elem_type;
    Type *pt = check_operand(ctx, e->slice_lit.ptr_expr);
    Type *lt = check_operand(ctx, e->slice_lit.len_expr);
    if (type_is_error(pt) || type_is_error(lt)) {
        return poison(e);
    }
    /* ptr must be a T*. The head is the slice type the literal yields, so
     * a read-only view is written `const T[] { ... }` and takes a T* or a
     * const T*, while a writable T[] cannot be built over a const T*. */
    Type *want_pt = type_pointer(ctx->arena, elem_type);
    if (pt->is_const) want_pt = type_make_const(ctx->arena, want_pt);
    if (pt->kind != TYPE_POINTER || !type_eq(pt, want_pt)) {
        diag_error(e->slice_lit.ptr_expr->loc,
            "slice ptr field: expected %s*, got %s",
            type_name(elem_type), type_name(pt));
    } else if (pt->is_const && !e->slice_lit.is_const) {
        diag_error(e->slice_lit.ptr_expr->loc,
            "slice ptr field is read-only (%s), so the view must be the "
            "read-only slice: write 'const %s[] { ptr = ..., len = ... }'",
            type_name(pt),
            type_name(type_make_const(ctx->arena, type_slice(ctx->arena, elem_type))
                          ->slice.elem));
    }
    /* len must be i64 (or widen to i64) */
    Type *len_type = type_int64();
    Expr *orig_len = e->slice_lit.len_expr;  /* before any widening wrap */
    bool len_type_ok = true;
    if (!type_eq(lt, len_type)) {
        if (type_can_widen(lt, len_type)) {
            e->slice_lit.len_expr = wrap_widen(ctx, e->slice_lit.len_expr, len_type);
        } else {
            diag_error(e->slice_lit.len_expr->loc,
                "slice len field: expected i64, got %s", type_name(lt));
            len_type_ok = false;
        }
    }
    /* A slice's length must be non-negative: bounds checks fold the
     * negative-index test into an unsigned compare
     * ((uint64_t)idx >= (uint64_t)len), which a negative len defeats.
     * Reject a negative literal here and mark a provably non-negative len
     * (len_nonneg) so codegen can skip the runtime guard. An unsigned len
     * is always >= 0; any other signed len is guarded at construction by
     * codegen, except in a const context, where const_fold_expr rejects a
     * negative value because no runtime guard is emitted there. */
    int64_t lit_len;
    bool len_is_lit = length_literal_value(orig_len, &lit_len);
    if (len_type_ok && type_is_integer(lt)) {
        /* A literal len is judged here; any other is guarded at
         * construction (codegen fc_chk_len). */
        if (len_is_lit) {
            char *msg = static_length_error("slice literal length", lit_len, false);
            if (msg) {
                diag_error(orig_len->loc, "%s", msg);
                free(msg);
            } else {
                e->slice_lit.len_nonneg = true;
            }
        } else if (!type_is_signed(lt)) {
            e->slice_lit.len_nonneg = true;
        }
    }
    Type *slice_type = type_slice(ctx->arena, elem_type);
    if (e->slice_lit.is_const)
        slice_type = type_make_const(ctx->arena, slice_type);
    e->type = slice_type;
    inherit_prov(e, e->slice_lit.ptr_expr);   /* a view of ptr's elements */
    return e->type;
}

/* A static_assert in a function: evaluated here, or for each instance when its
 * condition uses a const parameter. */
static Type *check_static_assert(CheckCtx *ctx, Expr *e) {
    /* A static_assert can be checked twice (on demand, then in order);
     * the type stamp marks it as already collected. */
    if (e->type) return e->type;
    if (ctx->in_conditional) {
        diag_error(e->loc,
            "static_assert is unconditional (FC evaluates no branches at "
            "compile time), so it may not appear inside if/match/loop/for/"
            "defer or a lambda body; move it to the top of the enclosing function body");
        e->type = type_void();
        return e->type;
    }
    Expr *cond = e->static_assert_expr.condition;
    Type *ct = check_expr(ctx, cond);
    if (!type_is_error(ct) && ct->kind != TYPE_BOOL) {
        diag_error(cond->loc, "static_assert condition must be bool, got %s",
                   type_name(ct));
    } else if (!type_is_error(ct)) {
        if (expr_refs_const_param(cond)) {
            /* Over const generic params: normalize to the context-free
             * node set and register it on the enclosing function's decl,
             * where mono_register checks it per instantiation. */
            Expr *norm = normalize_const_tree(ctx, cond, CONST_SLOT_ARG);
            if (norm) {
                e->static_assert_expr.condition = norm;
                Symbol *fs = ctx->active_fn_sym;
                if (!ctx->inferring && fs && fs->decl && fs->decl->kind == DECL_LET) {
                    /* Arena-backed append: the lists are tiny, and the
                     * arena is freed with the AST. */
                    Decl *fd = fs->decl;
                    int n = fd->let.static_assert_count;
                    StaticAssert *na = arena_alloc(ctx->arena,
                        sizeof(StaticAssert) * (size_t)(n + 1));
                    if (n > 0)
                        memcpy(na, fd->let.static_asserts,
                               sizeof(StaticAssert) * (size_t)n);
                    na[n].cond = norm;
                    na[n].msg = e->static_assert_expr.msg;
                    na[n].loc = e->loc;
                    na[n].owner = fd->let.name;
                    na[n].typed = true;
                    fd->let.static_asserts = na;
                    fd->let.static_assert_count = n + 1;
                }
            }
        } else {
            /* Fully concrete: fold and evaluate it here. */
            bool reported;
            Expr *folded = fold_to_literal(ctx, cond, true, &reported);
            if (!folded) {
                if (!reported)
                    diag_error(cond->loc,
                        "static_assert condition must be a compile-time constant expression");
            } else {
                bool val = folded->kind == EXPR_BOOL_LIT
                    ? folded->bool_lit.value : folded->int_lit.value != 0;
                if (!val)
                    diag_error(e->loc, "static assertion failed: %s",
                               e->static_assert_expr.msg);
            }
        }
    }
    e->type = type_void();
    return e->type;
}

static const char *loop_around_lambda(const CheckCtx *ctx) {
    return ctx->lambda_ctx && ctx->lambda_ctx->in_loop
         ? ": the loop is around this function, which cannot leave it for its caller" : "";
}

static Type *check_expr_inner(CheckCtx *ctx, Expr *e) {
    ctx->type_loc = e->loc;  /* best-effort loc for any type resolution in this expr */
    switch (e->kind) {
    case EXPR_INT_LIT:
        e->type = e->int_lit.lit_type;
        /* check_unary_prefix folds `-lit` into a literal marked negative (and
         * rejects a negated unsigned literal itself). A literal that does not
         * fit is poison, so nothing folds or judges its truncated value. */
        if (!check_int_literal_range(e->int_lit.value, e->type, e->loc,
                                     e->int_lit.out_of_range, e->int_lit.negative))
            return poison(e);
        return e->type;

    case EXPR_FLOAT_LIT:
        e->type = e->float_lit.lit_type;
        if (!check_float_literal_range(e->type, e->float_lit.out_of_range,
                                       e->float_lit.underflow, e->loc))
            return poison(e);
        return e->type;

    case EXPR_BOOL_LIT:
        e->type = type_bool();
        return e->type;

    case EXPR_CHAR_LIT:
        e->type = type_char();
        return e->type;

    case EXPR_VOID_LIT:
        e->type = type_void();
        return e->type;

    case EXPR_STRING_LIT:
        check_string_lit_length(e->string_lit.value, e->string_lit.length, e->loc);
        e->type = type_const_str();
        e->prov = PROV_STATIC;
        return e->type;

    case EXPR_CSTRING_LIT:
        e->type = type_const_cstr();
        e->prov = PROV_STATIC;
        return e->type;

    case EXPR_IDENT:
        return check_ident(ctx, e);

    case EXPR_BINARY:
        return check_binary(ctx, e);

    case EXPR_UNARY_PREFIX:
        return check_unary_prefix(ctx, e);

    case EXPR_UNARY_POSTFIX: {
        Type *ot = check_operand(ctx, e->unary_postfix.operand);
        if (type_is_error(ot)) { return poison(e); }
        if (e->unary_postfix.op == TOK_BANG) {
            /* Option unwrap T? -> T; result unwrap T! -> T (aborts with the code) */
            if (ot->kind == TYPE_RESULT) {
                e->type = ot->result.inner;
                    inherit_prov(e, e->unary_postfix.operand);
                return e->type;
            }
            if (ot->kind != TYPE_OPTION) {
                diag_error(e->loc, "unwrap (!) requires option or result type, got %s", type_name(ot));
                return poison(e);
            }
            e->type = ot->option.inner;
            inherit_prov(e, e->unary_postfix.operand);
            return e->type;
        }
        if (e->unary_postfix.op == TOK_QUESTION) {
            /* Propagation x?: unwraps like x!, but on failure returns the
               failure (err(code) or none) from the enclosing function instead
               of aborting. The function's return type must be the matching
               carrier; check_propagations validates that once the body is
               checked. */
            if (!ctx->lambda_ctx) {
                diag_error(e->loc, "propagation (?) requires an enclosing function");
                return poison(e);
            }
            if (ot->kind != TYPE_RESULT && ot->kind != TYPE_OPTION) {
                diag_error(e->loc, "propagation (?) requires option or result type, got %s",
                    type_name(ot));
                return poison(e);
            }
            e->type = ot->kind == TYPE_RESULT ? ot->result.inner : ot->option.inner;
            inherit_prov(e, e->unary_postfix.operand);
            LambdaCtx *lc = ctx->lambda_ctx;
            if (!ctx->inferring && (lc->for_body || lc->is_seq))
                return check_seq_propagation(ctx, e);
            DA_APPEND(lc->props, lc->prop_count, lc->prop_cap, e);
            return e->type;
        }
        diag_error(e->loc, "unsupported postfix operator");
        return poison(e);
    }

    case EXPR_FUNC:
        return check_func(ctx, e);

    case EXPR_FN_INST:      /* made checked (default_fn_inst) */
        return e->type;

    case EXPR_CALL:
        return check_call(ctx, e);

    case EXPR_IF: {
        Type *ct = check_operand(ctx, e->if_expr.cond);
        if (type_is_error(ct)) {
            /* Still check branches for more errors */
            Type *tt = check_expr(ctx, e->if_expr.then_body);
            if (e->if_expr.else_body) check_expr(ctx, e->if_expr.else_body);
            (void)tt;
            return poison(e);
        }
        if (!type_eq(ct, type_bool())) {
            diag_error(e->loc, "if condition must be bool, got %s", type_name(ct));
            Type *tt = check_expr(ctx, e->if_expr.then_body);
            if (e->if_expr.else_body) check_expr(ctx, e->if_expr.else_body);
            (void)tt;
            return poison(e);
        }
        Type *tt = check_expr(ctx, e->if_expr.then_body);
        Type *et = e->if_expr.else_body ? check_expr(ctx, e->if_expr.else_body) : NULL;
        if (e->if_expr.else_body) {
            if (type_is_error(tt) || type_is_error(et)) {
                /* Use whichever is non-error, or error if both */
                e->type = type_is_error(tt) ? et : tt;
                if (type_is_error(e->type) || type_is_unresolved(e->type)) return poison(e);
            }
            Type *unified = unify_branch(tt, et);
            if (!unified) {
                diag_error(e->loc, "if branches have different types: %s vs %s",
                    type_name(tt), type_name(et));
                return poison(e);
            }
            e->type = unified;
            /* Provenance comes from the value-producing branch(es); a diverging
               (never) branch yields no value and contributes none. */
            if (type_is_never(tt)) {
                inherit_prov(e, e->if_expr.else_body);
            } else if (type_is_never(et)) {
                inherit_prov(e, e->if_expr.then_body);
            } else {
                e->prov = merge_prov(e->if_expr.then_body->prov, e->if_expr.else_body->prov);
                e->elem_prov = merge_prov(e->if_expr.then_body->elem_prov,
                                          e->if_expr.else_body->elem_prov);
            }
        } else {
            /* No else: void, and the then-branch's value is dropped. */
            check_dropped_value(e->if_expr.then_body, tt);
            e->type = type_void();
        }
        return e->type;
    }

    case EXPR_BLOCK: {
        Scope *inner = scope_new(ctx->arena, ctx->scope);
        Scope *saved = ctx->scope;
        ctx->scope = inner;
        e->type = check_block(ctx, e->block.stmts, e->block.count, /*tail_used=*/true);
        if (e->block.count > 0) {
            inherit_prov(e, e->block.stmts[e->block.count - 1]);
        }
        ctx->scope = saved;
        return e->type;
    }

    case EXPR_GUARD: {
        /* guarded/unguarded (guard axis) and checked/unchecked (overflow axis) are
           transparent wrappers: type and provenance are the body's. Each toggles
           only its own lexical context for codegen; the two axes are independent. */
        bool overflow_axis = e->guard.is_overflow_axis;
        /* The guard axis stores "suppressed" (unguarded), the overflow axis
           stores "checked"; `enable` means guarded or checked respectively. */
        bool want = overflow_axis ? e->guard.enable : !e->guard.enable;
        bool *slot = overflow_axis ? &ctx->overflow_checked : &ctx->guards_suppressed;
        bool saved = *slot;
        *slot = want;
        Type *t = check_expr(ctx, e->guard.body);
        *slot = saved;
        e->type = t;
        inherit_prov(e, e->guard.body);
        /* An accepted marker must change the emitted code. Reject one that
           doesn't flip its axis's context, or whose body has no governed
           operation for it to toggle. Skip on an erroneous body. */
        if (!type_is_error(t)) {
            if (want == saved) {
                diag_error(e->loc,
                    overflow_axis
                      ? (e->guard.enable
                          ? "redundant 'checked': overflow checking is already enabled here"
                          : "redundant 'unchecked': overflow checking is already disabled here")
                      : (e->guard.enable
                          ? "redundant 'guarded': guards are already enabled here"
                          : "redundant 'unguarded': guards are already suppressed here"));
            } else if (!governed_effect_walk(e->guard.body, &overflow_axis)) {
                if (overflow_axis)
                    diag_error(e->loc,
                        "redundant '%s': no operation that can overflow "
                        "(+, -, *, signed /, signed negation, or lossy narrowing cast) "
                        "to %s",
                        e->guard.enable ? "checked" : "unchecked",
                        e->guard.enable ? "check" : "leave unchecked");
                else
                    diag_error(e->loc,
                        "redundant '%s': no guarded operation (float-to-int cast, "
                        "integer divide/modulo, slice index, or bit-field store) to %s",
                        e->guard.enable ? "guarded" : "unguarded",
                        e->guard.enable ? "re-enable" : "suppress");
            }
        }
        return e->type;
    }

    case EXPR_LET:
        return check_let(ctx, e);

    case EXPR_LET_DESTRUCT: {
        Type *t = check_operand(ctx, e->let_destruct.init);
        e->type = type_void();
        if (!type_is_error(t) && t->kind == TYPE_NEVER) {
            diag_error(e->loc, "cannot destructure: every path through this "
                "expression diverges (returns, breaks, or continues), so it has no value");
            t = type_error();
        } else if (!type_is_error(t) && t->kind != TYPE_STRUCT) {
            diag_error(e->loc, "cannot destructure non-struct type %s", type_name(t));
            t = type_error();
        }
        if (type_is_error(t)) {
            bind_pattern_poison(e->let_destruct.pattern, ctx);
            return e->type;
        }
        e->let_destruct.init_type = t;

        /* Generate temp name for the RHS struct value */
        e->let_destruct.tmp_name = arena_sprintf(ctx->arena, "_ds_%d", local_id_counter++);

        int first_local = ctx->scope->local_count;
        /* Every name the pattern binds is a piece of the destructured value, so
         * it inherits that value's provenance; otherwise `let {p, n} = {&x, 1}`
         * would drop the stack tag and let `p` escape the frame. */
        ProvPair saved_bind = ctx->bind_prov;
        ctx->bind_prov = prov_of(e->let_destruct.init);
        int errs = diag_error_count();
        if (e->let_destruct.pattern->kind == PAT_TUPLE)
            check_tuple_destruct(ctx, e->let_destruct.pattern, t, e->let_destruct.is_mut, e->loc);
        else
            check_destruct_pattern(ctx, e->let_destruct.pattern, t, e->let_destruct.is_mut, e->loc);
        bind_unbound_after_error(ctx, e->let_destruct.pattern, errs);
        ctx->bind_prov = saved_bind;
        check_dup_bindings(ctx->scope, first_local, "pattern");

        e->type = type_void();
        return e->type;
    }

    case EXPR_RETURN: {
        if (ctx->lambda_ctx && !ctx->inferring &&
            (ctx->lambda_ctx->for_body || ctx->lambda_ctx->is_seq))
            return check_seq_return(ctx, e);
        if (e->return_expr.value) {
            check_expr(ctx, e->return_expr.value);
            check_returned_value(ctx, ctx->lambda_ctx ? ctx->lambda_ctx->fn : NULL,
                                 e->return_expr.value, e->loc);
        }
        /* Register with the enclosing function so the value can be checked
           against the inferred return type once the body's tail type is known. */
        if (ctx->lambda_ctx) {
            LambdaCtx *lc = ctx->lambda_ctx;
            DA_APPEND(lc->returns, lc->return_count, lc->return_cap, e);
        }
        e->type = type_never();
        return e->type;
    }

    case EXPR_ASSIGN:
        return check_assign(ctx, e);

    case EXPR_CAST:
        return check_cast(ctx, e);

    case EXPR_BIT_CAST: {
        Type *from = check_operand(ctx, e->bit_cast_expr.operand);
        if (type_is_error(from)) { return poison(e); }
        Type *to = resolve_type(ctx, e->bit_cast_expr.target);
        e->bit_cast_expr.target = to;
        if (type_is_error(to)) { return poison(e); }
        int from_bytes = bit_cast_scalar_bytes(from);
        int to_bytes = bit_cast_scalar_bytes(to);
        /* Both sides must be fixed-width scalars (numeric or char, not
         * isize/usize/bool/pointer/aggregate). Point the diagnostic at whichever
         * side is ineligible. */
        if (from_bytes == 0 || to_bytes == 0) {
            diag_error(e->loc,
                "bit_cast requires fixed-width scalar types (a fixed-width "
                "integer, float, char, or bit-layout struct); %s is not one, in "
                "bit_cast(%s, %s)",
                to_bytes == 0 ? type_name(to) : type_name(from),
                type_name(to), type_name(from));
            return poison(e);
        }
        if (from_bytes != to_bytes) {
            diag_error(e->loc,
                "bit_cast requires equal-size types: %s is %d byte%s, %s is %d byte%s",
                type_name(to), to_bytes, to_bytes == 1 ? "" : "s",
                type_name(from), from_bytes, from_bytes == 1 ? "" : "s");
            return poison(e);
        }
        /* Size-matched scalar reinterpretation is a pure value with no
         * provenance and no runtime failure mode. */
        e->type = to;
        return e->type;
    }

    case EXPR_HASH:     /* checked where check_builtin_fn_call made it */
        return e->type;

    case EXPR_ENUM_OF: {
        Type *target = resolve_type(ctx, e->enum_of_expr.target);
        e->enum_of_expr.target = target;
        Type *ot = check_operand(ctx, e->enum_of_expr.operand);
        if (type_is_error(ot) || type_is_error(target)) {
            return poison(e);
        }
        if (target->kind != TYPE_ENUM) {
            diag_error(e->loc, "enum_of requires an enum type, got %s",
                type_name(target));
            return poison(e);
        }
        if (ot->kind == TYPE_ENUM) {
            diag_error(e->loc, "enum_of operand is already enum '%s'; cast "
                "out first: (%s) x", type_name(ot),
                type_name(type_enum_underlying(ot)));
            return poison(e);
        }
        if (!type_is_integer(ot)) {
            diag_error(e->loc, "enum_of requires an integer operand, got %s",
                type_name(ot));
            return poison(e);
        }
        e->type = type_option(ctx->arena, target);
        return e->type;
    }

    case EXPR_STRUCT_LIT:
        return check_struct_lit(ctx, e);

    case EXPR_TUPLE_LIT: {
        if (e->type) return e->type;
        int n = e->tuple_lit.elem_count;
        Type **elems = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)(n > 0 ? n : 1));
        bool err = false;
        for (int i = 0; i < n; i++) {
            Type *et = check_operand(ctx, e->tuple_lit.elems[i]);
            if (type_is_error(et)) {
                err = true;
            } else if (et->kind == TYPE_VOID || et->kind == TYPE_NEVER) {
                diag_error(e->tuple_lit.elems[i]->loc,
                    "tuple element %d has no value (type %s)", i, type_name(et));
                err = true;
            }
            elems[i] = et;
        }
        if (err) { return poison(e); }

        /* Build the synthesized tuple struct and canonicalize/register it.
         * resolve_type handles both concrete tuples (registered for codegen) and
         * generic tuples inside a generic body (registered later by monomorph). */
        Type *tup = type_tuple(ctx->arena, elems, n);
        tup = resolve_type(ctx, tup);
        e->type = tup;
        /* Propagate stack provenance from any stack-pointer element, as struct
         * literals do, so a tuple holding a stack pointer can't escape. */
        for (int i = 0; i < n; i++) {
            if (!type_has_provenance(e->tuple_lit.elems[i]->type)) continue;
            if (prov_is_followed(e->tuple_lit.elems[i]->prov))
                e->prov = merge_prov(e->prov, e->tuple_lit.elems[i]->prov);
            e->elem_prov = merge_prov(e->elem_prov, e->tuple_lit.elems[i]->elem_prov);
        }
        return e->type;
    }

    case EXPR_TYPE_VAR_REF: {
        /* A const generic param used as a value: behaves like an i32 integer
         * literal of the bound value (per-instance range check in
         * check_generic_const_param; codegen emits the literal). A standalone use
         * is itself kind evidence: a prefix var with no other occurrence is
         * pinned to const here. In a type body it is a const argument over the
         * type's own parameter (`next: s<'n * 2>*`), kept symbolic. */
        int kind = owner_param_kind(ctx, e->type_var_ref.name, GP_CONST);
        if (kind == GP_CONST) {
            e->type_var_ref.is_const_param = true;
            e->type = type_int32();
            return e->type;
        }
        /* A type body's parameter takes its kind from where it occurs, and
         * pass1 reported one that occurs as both. */
        if (kind >= 0 && !ctx->active_fn_sym) return poison(e);
        /* A type variable used standalone (not as 'a.property) */
        diag_error(e->loc, "type variable %s cannot be used as a value",
            e->type_var_ref.name);
        return poison(e);
    }

    case EXPR_FIELD:
        return check_field(ctx, e);

    case EXPR_DEREF_FIELD: {
        /* Produced only by check_field, which rewrites a `.`-on-pointer
           EXPR_FIELD to this kind; the parser never emits it. */
        Type *obj_type = check_operand(ctx, e->field.object);
        if (type_is_error(obj_type)) { return poison(e); }
        if (obj_type->kind != TYPE_POINTER) {
            diag_error(e->loc, "field access requires pointer type, got %s", type_name(obj_type));
            return poison(e);
        }
        return check_pointer_field(ctx, e, obj_type);
    }

    case EXPR_INDEX:
        return check_index(ctx, e);

    case EXPR_SLICE: {
        Type *obj_type = check_operand(ctx, e->slice.object);
        if (type_is_error(obj_type)) { return poison(e); }
        if (e->slice.lo) {
            Type *lo_type = check_operand(ctx, e->slice.lo);
            if (!type_is_error(lo_type) && !type_is_integer(lo_type)) {
                diag_error(e->loc, "slice index must be integer");
                return poison(e);
            }
        }
        if (e->slice.hi) {
            Type *hi_type = check_operand(ctx, e->slice.hi);
            if (!type_is_error(hi_type) && !type_is_integer(hi_type)) {
                diag_error(e->loc, "slice index must be integer");
                return poison(e);
            }
        }
        if (obj_type->kind != TYPE_SLICE) {
            diag_error(e->loc, "subslice requires slice type, got %s", type_name(obj_type));
            return poison(e);
        }
        e->type = obj_type;
        inherit_prov(e, e->slice.object);
        return e->type;
    }

    case EXPR_ARRAY_LIT:
        return check_array_lit(ctx, e);

    case EXPR_SLICE_LIT:
        return check_slice_lit(ctx, e);

    case EXPR_SOME: {
        Type *inner = check_expr(ctx, e->some_expr.value);
        if (reject_unknown_value(ctx, e->some_expr.value)) { return poison(e); }
        if (type_is_error(inner)) { return poison(e); }
        if (inner->kind == TYPE_VOID) {
            /* An option of void has no representation (`void value;` is not
             * C) and no meaning. void composes with `!` only. */
            diag_error(e->loc, "some() payload is a void expression; "
                "there is no void option type");
            return poison(e);
        }
        if (inner->kind == TYPE_NEVER) {
            diag_error(e->loc, "some() payload has no value (type never): every "
                "path through it diverges");
            return poison(e);
        }
        e->type = type_option(ctx->arena, inner);
        inherit_prov(e, e->some_expr.value);
        /* Null-sentinel options (T*?, any*?, cstr?) represent none as a null
         * pointer, so some(p) over a null p is indistinguishable from none.
         * Reject a provably-null payload outright; a not-provably-non-null
         * payload is guarded at construction in codegen (a generic 'a? whose
         * concrete type is a pointer is likewise guarded there). */
        if (inner->kind == TYPE_POINTER || inner->kind == TYPE_ANY_PTR) {
            if (ptr_value_provably_null(e->some_expr.value))
                diag_error(e->loc,
                    "some() of a null pointer is indistinguishable from none "
                    "(pointer options use null as the none sentinel)");
        }
        return e->type;
    }

    case EXPR_OK: {
        /* Bare `ok` (no payload) constructs the payload-less void! result. */
        if (!e->ok_expr.value) {
            e->type = type_result(ctx->arena, type_void());
            return e->type;
        }
        Type *inner = check_expr(ctx, e->ok_expr.value);
        if (reject_unknown_value(ctx, e->ok_expr.value)) { return poison(e); }
        if (type_is_error(inner)) { return poison(e); }
        if (inner->kind == TYPE_VOID) {
            diag_error(e->loc, "ok() payload is a void expression; a void! "
                "result is constructed with bare `ok` (no parens)");
            return poison(e);
        }
        if (inner->kind == TYPE_NEVER) {
            diag_error(e->loc, "ok() payload has no value (type never): every "
                "path through it diverges");
            return poison(e);
        }
        e->type = type_result(ctx->arena, inner);
        inherit_prov(e, e->ok_expr.value);
        return e->type;
    }

    case EXPR_ERR: {
        Type *target = resolve_type(ctx, e->err_expr.target);
        e->err_expr.target = target;
        Type *ct = check_operand(ctx, e->err_expr.code);
        if (type_is_error(target) || type_is_error(ct)) { return poison(e); }
        if (!type_eq(ct, type_int32())) {
            if (type_can_widen(ct, type_int32())) {
                e->err_expr.code = wrap_widen(ctx, e->err_expr.code, type_int32());
            } else {
                diag_error(e->loc, "err() code must be i32, got %s", type_name(ct));
                return poison(e);
            }
        }
        /* err == 0 is the ok tag, so err(T, 0) is unrepresentable. Reject a
         * provably-zero code outright; a not-provably-nonzero code is guarded
         * at construction in codegen, as some(p) is for a null p. */
        if (int_value_provably_zero(e->err_expr.code))
            diag_error(e->loc,
                "err() with code 0 is indistinguishable from ok "
                "(0 is the ok tag; error codes must be non-zero)");
        e->type = type_result(ctx->arena, target);
        return e->type;
    }

    case EXPR_ERROR_NAME: {
        /* error_name(e): a str? holding the fully-qualified name of a declared
         * error code; none for reserved-range (platform passthrough) and
         * negative codes. The str points into a static name table. */
        Type *ct = check_operand(ctx, e->error_name_expr.code);
        if (type_is_error(ct)) { return poison(e); }
        if (!type_eq(ct, type_int32())) {
            if (type_can_widen(ct, type_int32())) {
                e->error_name_expr.code =
                    wrap_widen(ctx, e->error_name_expr.code, type_int32());
            } else {
                diag_error(e->loc, "error_name() takes an i32 error code, got %s",
                    type_name(ct));
                return poison(e);
            }
        }
        /* const str: the name lives in a static table (string-literal rule) */
        e->type = type_option(ctx->arena, type_const_str());
        e->prov = PROV_STATIC;
        return e->type;
    }

    case EXPR_LOOP: {
        Scope *inner = scope_new(ctx->arena, ctx->scope);
        inner->loop_level++;            /* the body runs once per iteration */
        Scope *saved = ctx->scope;
        ctx->scope = inner;

        /* Set up break type tracking */
        Type *break_type = NULL;
        ProvPair break_prov = PROV_PAIR_UNKNOWN;
        Type **saved_break = ctx->loop_break_type;
        ProvPair *saved_break_prov = ctx->loop_break_prov;
        bool saved_in_for = ctx->in_for;
        ctx->loop_break_type = &break_type;
        ctx->loop_break_prov = &break_prov;
        ctx->in_for = false;

        pretaint_loop_body(ctx, ctx->scope, e->loop_expr.body, e->loop_expr.body_count);
        check_block(ctx, e->loop_expr.body, e->loop_expr.body_count, /*tail_used=*/false);

        ctx->scope = saved;
        ctx->loop_break_type = saved_break;
        ctx->loop_break_prov = saved_break_prov;
        ctx->in_for = saved_in_for;

        /* Loop type comes from break values; void if no break-with-value */
        e->type = break_type ? break_type : type_void();
        /* ...and so does its provenance, joined the way if/match do. What the
         * body itself makes is not in it: a break with that is an error. */
        e->prov = break_prov.prov;
        e->elem_prov = break_prov.elem_prov;
        return e->type;
    }

    case EXPR_FOR:
        return check_for(ctx, e);

    case EXPR_BREAK: {
        if (!ctx->loop_break_type && ctx->lambda_ctx && ctx->lambda_ctx->for_body) {
            if (e->break_expr.value)
                diag_error(e->loc, "break with value is not allowed in for loops");
            return become_return(ctx, e, false);
        }
        if (!ctx->loop_break_type) {
            diag_error(e->loc, "break outside of loop%s", loop_around_lambda(ctx));
            e->type = type_void();
            return e->type;
        }
        if (e->break_expr.value && ctx->in_for) {
            diag_error(e->loc, "break with value is not allowed in for loops");
            e->type = type_void();
            return e->type;
        }
        /* A valueless `break` contributes void to the loop's type, so
         * `break` and `break 5` in one loop are a mismatch; otherwise the
         * bare path would leave the emitted `_loop_result` unassigned. */
        Type *vt = e->break_expr.value ? check_expr(ctx, e->break_expr.value)
                                       : type_void();
        if (e->break_expr.value && break_keeps_iteration(ctx, e->break_expr.value))
            report_iteration_escape(e->loc, e->break_expr.value, vt);
        else if (e->break_expr.value && ctx->loop_break_prov)
            prov_pair_join(ctx->loop_break_prov, e->break_expr.value);
        if (ctx->inferring && *ctx->loop_break_type && type_is_unknown(*ctx->loop_break_type)) {
            if (!type_is_unknown(vt) || type_is_error(vt)) *ctx->loop_break_type = vt;
        } else if (!type_is_error(vt) || (ctx->inferring && !*ctx->loop_break_type)) {
            if (*ctx->loop_break_type == NULL) {
                *ctx->loop_break_type = vt;
            } else if (!type_eq(*ctx->loop_break_type, vt)) {
                Type *other = *ctx->loop_break_type;
                if (vt->kind == TYPE_VOID || other->kind == TYPE_VOID)
                    diag_error(e->loc, "break type mismatch: this loop mixes "
                        "`break` with `break <value>`; a loop that produces a "
                        "value needs one on every break (the other break "
                        "produces %s)",
                        type_name(vt->kind == TYPE_VOID ? other : vt));
                else
                    diag_error(e->loc, "break type mismatch: expected %s, got %s",
                        type_name(other), type_name(vt));
            }
        }
        e->type = type_never();
        return e->type;
    }

    case EXPR_CONTINUE: {
        if (!ctx->loop_break_type && ctx->lambda_ctx && ctx->lambda_ctx->for_body)
            return become_return(ctx, e, true);
        if (!ctx->loop_break_type) {
            diag_error(e->loc, "continue outside of loop%s", loop_around_lambda(ctx));
        }
        e->type = type_never();
        return e->type;
    }

    case EXPR_MATCH:
        return check_match(ctx, e);

    case EXPR_SIZE_OF: {
        Type *ty = resolve_type(ctx, e->size_of_expr.target);
        e->size_of_expr.target = ty;
        e->type = type_int64();
        return e->type;
    }

    case EXPR_ALIGN_OF: {
        Type *ty = resolve_type(ctx, e->align_of_expr.target);
        e->align_of_expr.target = ty;
        e->type = type_int64();
        return e->type;
    }

    case EXPR_DEFAULT: {
        Type *ty = resolve_type(ctx, e->default_expr.target);
        e->default_expr.target = ty;
        e->type = ty;
        return e->type;
    }

    case EXPR_FREE: {
        Type *ot = check_operand(ctx, e->free_expr.operand);
        Expr *mem = e->free_expr.allocator;
        bool mem_ok = !mem || check_allocator(ctx, mem, "free");
        if (type_is_error(ot) || !mem_ok) {
            e->type = type_void();
            return e->type;
        }
        if (ot->kind != TYPE_POINTER && ot->kind != TYPE_SLICE &&
            ot->kind != TYPE_ANY_PTR && ot->kind != TYPE_FUNC) {
            diag_error(e->loc, "free requires pointer, slice, or function value, got %s",
                       type_name(ot));
        }
        /* Escape analysis: reject free on non-heap memory */
        Provenance freed = prov_known(e->free_expr.operand->prov);
        if (freed == PROV_STATIC) {
            diag_error(e->loc, "cannot free static memory (string literal)");
        } else if (prov_is_stack(freed)) {
            if (ot->kind == TYPE_FUNC)
                diag_error(e->loc, "cannot free a stack closure; its context was "
                    "not heap-allocated; promote with alloc(lambda) first");
            else
                diag_error(e->loc, "cannot free stack-allocated memory");
        } else if (freed == PROV_ALLOCATOR && !custom_allocator(mem)) {
            diag_error(e->loc, "this memory came from an allocator, not the heap; give "
                "it back to the same one with free(p, mem)");
        } else if (freed == PROV_HEAP && custom_allocator(mem)) {
            diag_error(e->loc, "this memory came from the heap, not an allocator; free "
                "it with free(p)");
        }
        if (ot->is_const) {
            diag_error(e->loc, "cannot free const pointer/slice");
        }
        e->type = type_void();
        return e->type;
    }

    case EXPR_STATIC_ASSERT:
        return check_static_assert(ctx, e);

    case EXPR_ASSERT: {
        Type *ct = check_expr(ctx, e->assert_expr.condition);
        if (reject_unknown_value(ctx, e->assert_expr.condition)) { e->type = type_void(); return e->type; }
        if (!type_is_error(ct) && ct->kind != TYPE_BOOL) {
            diag_error(e->loc, "assert condition must be bool, got %s", type_name(ct));
        }
        if (e->assert_expr.message) {
            Type *mt = check_expr(ctx, e->assert_expr.message);
            if (!type_is_error(mt)) {
                if (mt->kind != TYPE_SLICE || mt->slice.elem->kind != TYPE_UINT8) {
                    diag_error(e->loc, "assert message must be str, got %s", type_name(mt));
                }
            }
        }
        e->type = type_void();
        return e->type;
    }

    case EXPR_ATOMIC_LOAD: {
        Type *pt = check_operand(ctx, e->atomic_load.ptr);
        if (type_is_error(pt)) { return poison(e); }
        if (!atomic_pointee_ok(pt, e->loc, e->atomic_load.is_volatile
                ? "volatile_load" : "atomic_load_acquire",
                e->atomic_load.is_volatile ? CELL_VOLATILE : CELL_ATOMIC)) {
            return poison(e);
        }
        e->type = pt->pointer.pointee;
        return e->type;
    }

    case EXPR_ATOMIC_STORE: {
        Type *pt = check_operand(ctx, e->atomic_store.ptr);
        Type *vt = check_operand(ctx, e->atomic_store.value);
        e->type = type_void();
        if (type_is_error(pt) || type_is_error(vt)) return e->type;
        const char *op = e->atomic_store.is_volatile ? "volatile_store" : "atomic_store_release";
        if (!atomic_pointee_ok(pt, e->loc, op,
                e->atomic_store.is_volatile ? CELL_VOLATILE : CELL_ATOMIC)) return e->type;
        if (pt->is_const) {
            diag_error(e->loc, "cannot %s through const pointer", op);
            return e->type;
        }
        atomic_operand_fit(ctx, &e->atomic_store.value, vt, pt->pointer.pointee, op, "value",
                           e->loc);
        atomic_store_escape(ctx, e->atomic_store.ptr, e->atomic_store.value, op, e->loc);
        return e->type;
    }

    case EXPR_ATOMIC_RMW:
        return check_atomic_rmw(ctx, e);

    case EXPR_ASM:
        return check_asm(ctx, e);

    case EXPR_DEFER: {
        check_statement_acts(e->defer_expr.value, check_operand(ctx, e->defer_expr.value));
        if (expr_contains_control_flow(e->defer_expr.value)) {
            diag_error(e->loc, "deferred expression must not contain return, break, "
                "continue, or '?' propagation");
        }
        e->type = type_void();
        return e->type;
    }

    case EXPR_IGNORE: {
        /* Evaluate the operand for its side effects and yield void. This is the
         * explicit ignore for a result (like `let _ =`) and also voids a value-
         * returning tail so a block needs no trailing `void()`. Ignoring an
         * operand that produces no value is an error, as a redundant guard
         * marker is. */
        check_ignored_type(e, check_expr(ctx, e->ignore_expr.value));
        e->type = type_void();
        return e->type;
    }

    case EXPR_YIELD:
        return check_yield(ctx, e);

    case EXPR_YIELD_ALL:
        return check_yield_all(ctx, e);

    case EXPR_ALLOC:
        return check_alloc(ctx, e);

    case EXPR_INTERP_STRING:
        return check_interp_string(ctx, e);

    case EXPR_ERROR:
        /* Parse-error placeholder; the parser already reported it. Type it as
           poison so it propagates without cascading. It exists only when
           diag_error_count() > 0. */
        return poison(e);
    }
    diag_fatal(e->loc, "unsupported expression kind in type checker (kind=%d)", e->kind);
}

/* Resolve a pattern constant path (group.member / mod.group.member) by
 * synthesizing the equivalent expression chain and type-checking it, so name
 * resolution (imports, module nesting, privacy, shadowing) is the same as in
 * expression position. Returns the resolved error constant's assigned
 * literal, or NULL after a diagnostic has been emitted. */
static const Expr *resolve_pattern_const_path(CheckCtx *ctx, Pattern *pat) {
    Expr *node = arena_alloc(ctx->arena, sizeof(Expr));
    node->kind = EXPR_IDENT;
    node->loc = pat->loc;
    node->ident.name = pat->const_path.parts[0];
    for (int i = 1; i < pat->const_path.part_count; i++) {
        Expr *f = arena_alloc(ctx->arena, sizeof(Expr));
        f->kind = EXPR_FIELD;
        f->loc = pat->loc;
        f->field.object = node;
        f->field.name = pat->const_path.parts[i];
        f->field.name_loc = pat->loc;
        node = f;
    }
    Type *t = check_expr(ctx, node);
    if (type_is_error(t)) return NULL;  /* diagnostic already emitted */
    const Expr *lit = error_const_literal(node);
    if (!lit) {
        const char *path = "";
        for (int i = 0; i < pat->const_path.part_count; i++)
            path = arena_sprintf(ctx->arena, "%s%s%s", path, i ? "." : "",
                                 pat->const_path.parts[i]);
        diag_error(pat->loc,
            "'%s' in a pattern must name a declared error constant "
            "(a member of an 'error' group)", path);
        return NULL;
    }
    return lit;
}

static void check_match_pattern(CheckCtx *ctx, Pattern *pat, Type *type);

static LocalBinding *scope_own(Scope *s, const char *name) {
    for (int i = 0; i < s->local_count; i++)
        if (s->locals[i].name == name) return &s->locals[i];
    return NULL;
}

/* Give the pattern's bindings of a name the C name `scope` has for it. */
static void share_binding_names(Pattern *p, void *scope) {
    if (p->kind == PAT_BINDING) {
        LocalBinding *b = scope_own(scope, p->binding.name);
        if (b) p->binding.codegen_name = b->codegen_name;
    }
    pattern_for_each_child(p, share_binding_names, scope);
}

static void report_partial_binding(const LocalBinding *b) {
    Type *t = b->type;
    bool variants = t && (t->kind == TYPE_UNION || t->kind == TYPE_ENUM);
    diag_error(b->def_loc, "'%s' is not bound in every alternative of this pattern%s%s%s%s",
               b->name, variants ? ", nor is it a variant of " : "",
               variants ? (t->kind == TYPE_UNION ? "union '" : "enum '") : "",
               variants ? type_name(t) : "", variants ? "'" : "");
}

/* Check an or-pattern's alternatives, each in a scope of its own, and bind the
 * names they share. Every alternative binds the same names, each at one type,
 * so the arm's body means the same whichever of them matched. */
static void check_or_pattern(CheckCtx *ctx, Pattern *pat, Type *type) {
    Scope *outer = ctx->scope, *first = NULL;
    for (int i = 0; i < pat->or_pat.alt_count; i++) {
        Pattern *alt = pat->or_pat.alts[i];
        Scope *own = scope_new(ctx->arena, outer);
        int errs = diag_error_count();
        ctx->scope = own;
        check_match_pattern(ctx, alt, type);
        ctx->scope = outer;
        check_dup_bindings(own, 0, "pattern");
        if (!first) {
            first = own;
            continue;
        }
        share_binding_names(alt, first);
        /* A malformed alternative may have stopped before binding its names. */
        if (diag_error_count() > errs) continue;
        for (int k = 0; k < own->local_count; k++) {
            LocalBinding *b = &own->locals[k], *f = scope_own(first, b->name);
            if (!f) {
                report_partial_binding(b);
            } else if (!type_is_error(f->type) && !type_is_error(b->type) &&
                       !type_eq(f->type, b->type)) {
                diag_error(b->def_loc, "'%s' is %s here and %s in an alternative before it; "
                           "every alternative binds a name at the same type",
                           b->name, type_name(b->type), type_name(f->type));
                f->type = type_error();
            }
        }
        for (int k = 0; k < first->local_count; k++) {
            LocalBinding *f = &first->locals[k];
            if (type_is_error(f->type) || scope_own(own, f->name)) continue;
            report_partial_binding(f);
            f->type = type_error();     /* reported once, and not at its uses */
        }
    }
    for (int k = 0; k < first->local_count; k++) {
        LocalBinding *f = &first->locals[k];
        LocalBinding *b = scope_add(outer, f->name, f->codegen_name, f->type, false, f->def_loc);
        b->prov = f->prov;
        b->elem_prov = f->elem_prov;
    }
}

/* Recursively check any pattern in a match arm, resolving types and adding bindings.
   A bare name that is one of the subject's variants becomes PAT_VARIANT. */
static void check_match_pattern(CheckCtx *ctx, Pattern *pat, Type *type) {
    if (type_is_error(type)) {
        bind_pattern_poison(pat, ctx);
        return;
    }
    type = resolve_type(ctx, type);
    switch (pat->kind) {
    case PAT_WILDCARD:
    case PAT_ERROR:   /* malformed pattern: treat as wildcard, bind nothing */
        break;
    case PAT_BINDING:
        /* A bare name that names one of the union's variants is that variant,
         * not a binding. A payload variant must be matched with its payload
         * pattern; written bare it is an error (it would otherwise bind the
         * whole value and match everything), read on as `name(_)`. */
        if (type->kind == TYPE_UNION) {
            for (int v = 0; v < type->unio.variant_count; v++) {
                if (type->unio.variants[v].name != pat->binding.name) continue;
                Pattern *payload = NULL;
                if (type->unio.variants[v].payload) {
                    diag_error(pat->loc, "variant '%s' carries a payload; match it as "
                        "`%s(x)`, or `%s(_)` to ignore the payload",
                        pat->binding.name, pat->binding.name, pat->binding.name);
                    payload = arena_alloc(ctx->arena, sizeof(Pattern));
                    payload->kind = PAT_WILDCARD;
                    payload->loc = pat->loc;
                }
                pat->kind = PAT_VARIANT;
                pat->variant.variant = pat->binding.name;
                pat->variant.payload = payload;
                return;
            }
        }
        /* Enum subjects: a bare name matching a variant is that variant. */
        if (type_enum_variant(type, pat->binding.name)) {
            pat->kind = PAT_VARIANT;
            pat->variant.variant = pat->binding.name;
            pat->variant.payload = NULL;
            return;
        }
        if (!pat->binding.codegen_name)
            pat->binding.codegen_name = local_c_name(ctx->arena, pat->binding.name);
        pat->binding.type = type;
        add_pattern_binding(ctx, pat->binding.name, pat->binding.codegen_name,
                            type, false, pat->loc);
        break;
    case PAT_INT_LIT:
        if (type->kind == TYPE_ENUM) {
            diag_error(pat->loc, "integer pattern on enum type %s; match its "
                "variants by name", type_name(type));
            return;
        }
        if (!type_is_integer(type)) {
            diag_error(pat->loc, "integer pattern on non-integer type %s", type_name(type));
            return;
        }
        check_int_literal_range(pat->int_lit.value, type, pat->loc,
                                pat->int_lit.out_of_range, pat->int_lit.negative);
        break;
    case PAT_CONST_PATH: {
        /* A declared error constant: resolve the path and rewrite the node in
         * place to PAT_INT_LIT with the assigned code, so exhaustiveness /
         * duplicate analysis and codegen see a plain integer literal. */
        const Expr *lit = resolve_pattern_const_path(ctx, pat);
        if (!lit) return;  /* diagnostic already emitted */
        pat->kind = PAT_INT_LIT;
        pat->int_lit.value = lit->int_lit.value;
        pat->int_lit.lit_type = type_error_code();
        pat->int_lit.out_of_range = false;
        pat->int_lit.negative = false;
        if (!type_is_integer(type)) {
            diag_error(pat->loc, "integer pattern on non-integer type %s", type_name(type));
            return;
        }
        check_int_literal_range(pat->int_lit.value, type, pat->loc, false, false);
        break;
    }
    case PAT_BOOL_LIT:
        if (!type_eq(type, type_bool())) {
            diag_error(pat->loc, "bool pattern on non-bool type %s", type_name(type));
            return;
        }
        break;
    case PAT_CHAR_LIT:
        if (!type_eq(type, type_char())) {
            diag_error(pat->loc, "char pattern on non-char type %s", type_name(type));
            return;
        }
        break;
    case PAT_STRING_LIT:
        if (!is_str_type(type)) {
            diag_error(pat->loc, "string pattern on non-str type %s", type_name(type));
            return;
        }
        /* The pattern is emitted as an fc_str constant. */
        check_string_lit_length(pat->string_lit.value, pat->string_lit.length, pat->loc);
        break;
    case PAT_SOME:
        if (type->kind != TYPE_OPTION) {
            diag_error(pat->loc, "some pattern on non-option type %s", type_name(type));
            return;
        }
        if (pat->some_pat.inner)
            check_match_pattern(ctx, pat->some_pat.inner, type->option.inner);
        break;
    case PAT_NONE:
        if (type->kind != TYPE_OPTION) {
            diag_error(pat->loc, "none pattern on non-option type %s", type_name(type));
            return;
        }
        break;
    case PAT_OK: {
        if (type->kind != TYPE_RESULT) {
            diag_error(pat->loc, "ok pattern on non-result type %s", type_name(type));
            return;
        }
        /* Bare `ok` matches only the payload-less ok of void! (as `| empty`
         * matches a no-payload variant); every other result needs a payload
         * pattern. A type-var inner ('a!) takes the payload form, which an
         * instance with void there refuses (check_void_pattern). */
        bool void_inner = type->result.inner &&
                          type->result.inner->kind == TYPE_VOID;
        if (pat->some_pat.inner && void_inner) {
            diag_error(pat->loc, "ok of %s carries no payload; write bare `ok`",
                type_name(type));
            return;
        }
        if (!pat->some_pat.inner && !void_inner) {
            diag_error(pat->loc, "ok pattern on %s needs a payload pattern; "
                "write ok(<pattern>)", type_name(type));
            return;
        }
        pat->some_pat.ok_type = type->result.inner;
        if (pat->some_pat.inner)
            check_match_pattern(ctx, pat->some_pat.inner, type->result.inner);
        break;
    }
    case PAT_ERR:
        if (type->kind != TYPE_RESULT) {
            diag_error(pat->loc, "err pattern on non-result type %s", type_name(type));
            return;
        }
        /* The err payload is the i32 code; bindings display as `error`, an
         * i32 alias that affects display only. */
        if (pat->some_pat.inner)
            check_match_pattern(ctx, pat->some_pat.inner, type_error_code());
        break;
    case PAT_VARIANT: {
        if (type->kind == TYPE_ENUM) {
            if (pat->variant.payload) {
                diag_error(pat->loc, "enum variant '%s' carries no payload",
                    pat->variant.variant);
                return;
            }
            if (!type_enum_variant(type, pat->variant.variant))
                diag_error(pat->loc, "enum '%s' has no variant '%s'",
                    type_name(type), pat->variant.variant);
            return;
        }
        if (type->kind != TYPE_UNION) {
            diag_error(pat->loc, "variant pattern on non-union type %s", type_name(type));
            return;
        }
        bool found = false;
        for (int v = 0; v < type->unio.variant_count; v++) {
            if (type->unio.variants[v].name != pat->variant.variant) continue;
            found = true;
            /* The pattern's shape says whether the variant has a payload, as
             * for `ok` on a result. (A bare payload variant is reported as a
             * PAT_BINDING and reaches here with a wildcard payload.) */
            Type *payload = type->unio.variants[v].payload;
            if (pat->variant.payload && !payload) {
                diag_error(pat->loc, "variant '%s' carries no payload; write bare `%s`",
                    pat->variant.variant, pat->variant.variant);
                return;
            }
            if (payload)
                check_match_pattern(ctx, pat->variant.payload, resolve_type(ctx, payload));
            break;
        }
        if (!found) {
            diag_error(pat->loc, "union '%s' has no variant '%s'",
                type_name(type), pat->variant.variant);
            return;
        }
        break;
    }
    case PAT_TUPLE: {
        if (type->kind != TYPE_STRUCT || !type->struc.is_tuple) {
            diag_error(pat->loc, "tuple pattern on non-tuple type %s", type_name(type));
            return;
        }
        if (pat->tuple_pat.pattern_count != type->struc.field_count) {
            diag_error(pat->loc, "tuple %s has %d elements but the pattern matches %d",
                type_name(type), type->struc.field_count, pat->tuple_pat.pattern_count);
            return;
        }
        pat->tuple_pat.resolved_types = arena_alloc(ctx->arena,
            sizeof(Type*) * (size_t)(pat->tuple_pat.pattern_count > 0 ? pat->tuple_pat.pattern_count : 1));
        for (int i = 0; i < pat->tuple_pat.pattern_count; i++) {
            Type *elem_type = resolve_type(ctx, type->struc.fields[i].type);
            pat->tuple_pat.resolved_types[i] = elem_type;
            check_match_pattern(ctx, pat->tuple_pat.patterns[i], elem_type);
        }
        return;
    }
    case PAT_STRUCT: {
        if (type->kind != TYPE_STRUCT) {
            diag_error(pat->loc, "struct pattern on non-struct type %s", type_name(type));
            return;
        }
        if (type->struc.is_tuple) {
            diag_error(pat->loc, "use a positional pattern '{ a, b }' to match tuple type %s",
                type_name(type));
            return;
        }
        if (type->struc.is_c_union) {
            diag_error(pat->loc, "cannot pattern match on extern union type '%s'",
                type_name(type));
            return;
        }
        for (int fi = 0; fi < pat->struc.field_count; fi++) {
            const char *fname = pat->struc.fields[fi].name;
            Type *field_type = resolve_type(ctx, struct_field_type(type, fname));
            if (!field_type) {
                diag_error(pat->loc, "struct '%s' has no field '%s'", type_name(type), fname);
                continue;
            }
            pat->struc.fields[fi].resolved_type = field_type;
            check_match_pattern(ctx, pat->struc.fields[fi].pattern, field_type);
        }
        break;
    }
    case PAT_OR:
        check_or_pattern(ctx, pat, type);
        break;
    }
}

/* ---- Maranget exhaustiveness checking ---- */

/* Constructor representation for the pattern matrix */
typedef enum {
    CTOR_TRUE, CTOR_FALSE,
    CTOR_SOME, CTOR_NONE,
    CTOR_OK, CTOR_ERR,
    CTOR_VARIANT,
    CTOR_STRUCT,
    CTOR_INT_LIT, CTOR_CHAR_LIT, CTOR_STRING_LIT,
} CtorKind;

typedef struct {
    CtorKind kind;
    const char *name;   /* variant name (CTOR_VARIANT) or struct name */
    int arity;          /* number of sub-patterns */
    uint64_t int_val;   /* for CTOR_INT_LIT */
    uint8_t char_val;   /* for CTOR_CHAR_LIT */
    const unsigned char *str_val; /* for CTOR_STRING_LIT: the decoded bytes */
    int str_len;
} Ctor;

typedef struct MatPat MatPat;
struct MatPat {
    bool is_wildcard;
    Ctor ctor;
    MatPat *sub;        /* array of arity sub-patterns */
};

typedef struct { MatPat *elems; int len; int id; } PatRow;   /* id: the row's source, kept through specialization */
typedef struct { PatRow *rows; int row_count; int col_count; } PatMatrix;
typedef struct { Type **elems; int len; } TypeRow;

static bool ctor_eq(Ctor *a, Ctor *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case CTOR_VARIANT: return a->name == b->name;
    case CTOR_INT_LIT: return a->int_val == b->int_val;
    case CTOR_CHAR_LIT: return a->char_val == b->char_val;
    case CTOR_STRING_LIT:
        return a->str_len == b->str_len &&
               memcmp(a->str_val, b->str_val, (size_t)a->str_len) == 0;
    default: return true;
    }
}

/* The first of `all` that is not among `heads`, or NULL. */
static Ctor *first_missing_ctor(Ctor *all, int all_count, Ctor *heads, int head_count) {
    for (int i = 0; i < all_count; i++) {
        bool found = false;
        for (int j = 0; j < head_count && !found; j++) found = ctor_eq(&all[i], &heads[j]);
        if (!found) return &all[i];
    }
    return NULL;
}

static MatPat matpat_wild(void) {
    MatPat m = { .is_wildcard = true };
    return m;
}

/* Convert AST Pattern to MatPat */
static MatPat pat_to_matpat(CheckCtx *ctx, Pattern *pat, Type *type) {
    Arena *a = ctx->arena;
    MatPat m = {0};
    type = resolve_type(ctx, type);
    switch (pat->kind) {
    case PAT_WILDCARD:
    case PAT_BINDING:
    case PAT_ERROR:      /* malformed pattern: matches anything */
    case PAT_CONST_PATH: /* survives check_match_pattern only when resolution
                            failed (else it becomes PAT_INT_LIT); a wildcard
                            avoids an exhaustiveness cascade */
        m.is_wildcard = true;
        return m;
    case PAT_BOOL_LIT:
        m.ctor.kind = pat->bool_lit.value ? CTOR_TRUE : CTOR_FALSE;
        m.ctor.arity = 0;
        return m;
    case PAT_SOME:
        m.ctor.kind = CTOR_SOME;
        m.ctor.arity = 1;
        m.sub = arena_alloc(a, sizeof(MatPat));
        if (pat->some_pat.inner) {
            Type *inner = (type && type->kind == TYPE_OPTION) ? type->option.inner : NULL;
            m.sub[0] = pat_to_matpat(ctx, pat->some_pat.inner, inner);
        } else {
            m.sub[0] = matpat_wild();
        }
        return m;
    case PAT_NONE:
        m.ctor.kind = CTOR_NONE;
        m.ctor.arity = 0;
        return m;
    case PAT_OK:
        m.ctor.kind = CTOR_OK;
        m.ctor.arity = 1;
        m.sub = arena_alloc(a, sizeof(MatPat));
        if (pat->some_pat.inner) {
            Type *inner = (type && type->kind == TYPE_RESULT) ? type->result.inner : NULL;
            m.sub[0] = pat_to_matpat(ctx, pat->some_pat.inner, inner);
        } else {
            m.sub[0] = matpat_wild();
        }
        return m;
    case PAT_ERR:
        m.ctor.kind = CTOR_ERR;
        m.ctor.arity = 1;
        m.sub = arena_alloc(a, sizeof(MatPat));
        if (pat->some_pat.inner)
            m.sub[0] = pat_to_matpat(ctx, pat->some_pat.inner, type_error_code());
        else
            m.sub[0] = matpat_wild();
        return m;
    case PAT_VARIANT: {
        m.ctor.kind = CTOR_VARIANT;
        m.ctor.name = pat->variant.variant;
        if (pat->variant.payload) {
            m.ctor.arity = 1;
            m.sub = arena_alloc(a, sizeof(MatPat));
            const UnionVariant *uv = type_union_variant(type, pat->variant.variant);
            m.sub[0] = pat_to_matpat(ctx, pat->variant.payload, uv ? uv->payload : NULL);
        } else {
            m.ctor.arity = 0;
        }
        return m;
    }
    case PAT_STRUCT: {
        /* Struct patterns expand to one sub-pattern per field in definition order.
         * Omitted fields become wildcards. */
        int nfields = 0;
        StructField *fields = NULL;
        if (type && type->kind == TYPE_STRUCT) {
            nfields = type->struc.field_count;
            fields = type->struc.fields;
        }
        m.ctor.kind = CTOR_STRUCT;
        m.ctor.name = type ? type->struc.name : NULL;
        m.ctor.arity = nfields;
        m.sub = arena_alloc(a, nfields * sizeof(MatPat));
        for (int i = 0; i < nfields; i++)
            m.sub[i] = matpat_wild();
        /* Fill in explicitly mentioned fields */
        for (int pi = 0; pi < pat->struc.field_count; pi++) {
            const StructField *f = type_struct_field(type, pat->struc.fields[pi].name);
            if (f) m.sub[f - fields] = pat_to_matpat(ctx, pat->struc.fields[pi].pattern, f->type);
        }
        return m;
    }
    case PAT_INT_LIT:
        m.ctor.kind = CTOR_INT_LIT;
        m.ctor.int_val = pat->int_lit.value;
        m.ctor.arity = 0;
        return m;
    case PAT_CHAR_LIT:
        m.ctor.kind = CTOR_CHAR_LIT;
        m.ctor.char_val = pat->char_lit.value;
        m.ctor.arity = 0;
        return m;
    case PAT_STRING_LIT:
        m.ctor.kind = CTOR_STRING_LIT;
        /* Compared by value: "a" and "\x61" are the same constructor. */
        m.ctor.str_len = decode_str_lit(pat->string_lit.value, pat->string_lit.length, NULL);
        m.ctor.str_val = arena_alloc(a, (size_t)m.ctor.str_len + 1);
        decode_str_lit(pat->string_lit.value, pat->string_lit.length,
                       (unsigned char *)m.ctor.str_val);
        m.ctor.arity = 0;
        return m;
    case PAT_OR:
        /* flatten_or_pattern removes PAT_OR before this point; a wildcard is
           the safe default. */
        m.is_wildcard = true;
        return m;
    case PAT_TUPLE: {
        /* A tuple has a single (struct-like) constructor; sub-patterns are
         * positional, one per element, all present (no omitted positions). */
        int nfields = (type && type->kind == TYPE_STRUCT) ? type->struc.field_count : 0;
        m.ctor.kind = CTOR_STRUCT;
        m.ctor.name = type ? type->struc.name : NULL;
        m.ctor.arity = nfields;
        m.sub = arena_alloc(a, (nfields > 0 ? nfields : 1) * sizeof(MatPat));
        for (int i = 0; i < nfields; i++) {
            if (i < pat->tuple_pat.pattern_count)
                m.sub[i] = pat_to_matpat(ctx, pat->tuple_pat.patterns[i],
                                         type->struc.fields[i].type);
            else
                m.sub[i] = matpat_wild();
        }
        return m;
    }
    }
    m.is_wildcard = true;
    return m;
}

#define MAX_OR_EXPANSION 1024

/* An or-pattern alternative, at any depth of an arm's pattern, numbered in
 * the order flattening reaches it. */
typedef struct {
    Pattern *pat;
    int parent;   /* the alternative this one sits inside, or -1 */
} OrAlt;

/* The or-pattern alternatives one flattened pattern was built from. */
typedef struct { int *ids; int count; } AltSet;

/* Flattening state. When `track` is set, every alternative reached is
 * appended to `alts` (malloc'd; the caller frees it), and each flattened
 * pattern comes with the AltSet of the alternatives it chose. */
typedef struct {
    CheckCtx *ctx;
    SrcLoc match_loc;
    bool track;
    OrAlt *alts;
    int alt_count, alt_cap;
    int parent;   /* the alternative being flattened, -1 outside any */
} Flattener;

static int flatten_or_pattern(Flattener *f, Pattern *pat, Pattern ***out, AltSet **sets);

static AltSet altset_union(Arena *a, AltSet x, AltSet y) {
    if (y.count == 0) return x;
    if (x.count == 0) return y;
    AltSet r = { arena_alloc(a, sizeof(int) * (size_t)(x.count + y.count)), x.count + y.count };
    memcpy(r.ids, x.ids, sizeof(int) * (size_t)x.count);
    memcpy(r.ids + x.count, y.ids, sizeof(int) * (size_t)y.count);
    return r;
}

/* Flatten the or-patterns inside the `n` sub-patterns of a struct or tuple
 * pattern into every combination, as a flat array: sub-pattern i of
 * combination k is (*combos)[k * n + i], in the order the sub-patterns' own
 * alternatives appear. Returns the number of combinations, 0 when no
 * sub-pattern holds an or-pattern (the caller keeps its pattern), or -1 after
 * reporting too many. When tracking, (*sets)[k] is combination k's AltSet. */
static int flatten_product(Flattener *f, Pattern **subs, int n, Pattern ***combos,
                           AltSet **sets) {
    Arena *a = f->ctx->arena;
    int slots = n > 0 ? n : 1;
    Pattern ***alts = arena_alloc(a, sizeof(Pattern **) * (size_t)slots);
    AltSet **alt_sets = arena_alloc(a, sizeof(AltSet *) * (size_t)slots);
    int *counts = arena_alloc(a, sizeof(int) * (size_t)slots);
    bool any_expanded = false;
    for (int i = 0; i < n; i++) {
        counts[i] = flatten_or_pattern(f, subs[i], &alts[i], sets ? &alt_sets[i] : NULL);
        if (counts[i] < 0) return -1;
        if (counts[i] > 1 || alts[i][0] != subs[i]) any_expanded = true;
    }
    if (!any_expanded) return 0;
    long long total = 1;
    for (int i = 0; i < n; i++) {
        total *= counts[i];
        if (total > MAX_OR_EXPANSION) {
            diag_error(f->match_loc,
                "or-pattern expands to too many combinations; simplify the pattern");
            return -1;
        }
    }
    *combos = arena_alloc(a, sizeof(Pattern *) * (size_t)(total * slots));
    if (sets) *sets = arena_alloc(a, sizeof(AltSet) * (size_t)total);
    int *idx = arena_alloc(a, sizeof(int) * (size_t)slots);   /* zero-filled */
    for (long long k = 0; k < total; k++) {
        AltSet s = {0};
        for (int i = 0; i < n; i++) {
            (*combos)[k * n + i] = alts[i][idx[i]];
            if (sets) s = altset_union(a, s, alt_sets[i][idx[i]]);
        }
        if (sets) (*sets)[k] = s;
        for (int i = n - 1; i >= 0; i--) {   /* odometer: last sub-pattern fastest */
            if (++idx[i] < counts[i]) break;
            idx[i] = 0;
        }
    }
    return (int)total;
}

/* Flatten a pattern into an array of or-free Pattern* via cartesian product over
   all PAT_OR positions. Leaf and or-free subtrees are shared with the input.
   Returns the number of flattened patterns (>=1) and sets *out, or returns -1
   and emits a diagnostic if the expansion exceeds MAX_OR_EXPANSION. `sets` is
   non-NULL exactly when f->track is set; it receives each result's AltSet. */
static int flatten_or_pattern(Flattener *f, Pattern *pat, Pattern ***out, AltSet **sets) {
    diag_stack_check(pat->loc);
    Arena *a = f->ctx->arena;

    switch (pat->kind) {
    case PAT_WILDCARD:
    case PAT_BINDING:
    case PAT_INT_LIT:
    case PAT_CHAR_LIT:
    case PAT_BOOL_LIT:
    case PAT_STRING_LIT:
    case PAT_NONE:
    case PAT_ERROR:      /* malformed pattern: an or-free leaf (wildcard-like) */
    case PAT_CONST_PATH: /* or-free leaf (rewritten to PAT_INT_LIT during checking) */
        break;
    case PAT_OR: {
        Pattern **tmp = NULL;
        AltSet *tmp_sets = NULL;
        int count = 0, cap = 0, set_count = 0, set_cap = 0;
        int outer = f->parent;
        for (int i = 0; i < pat->or_pat.alt_count; i++) {
            AltSet own = {0};
            if (f->track) {
                OrAlt alt = { pat->or_pat.alts[i], outer };
                own.ids = arena_alloc(a, sizeof(int));
                own.ids[0] = f->alt_count;
                own.count = 1;
                f->parent = f->alt_count;
                DA_APPEND(f->alts, f->alt_count, f->alt_cap, alt);
            }
            Pattern **sub;
            AltSet *sub_sets = NULL;
            int sc = flatten_or_pattern(f, pat->or_pat.alts[i], &sub, sets ? &sub_sets : NULL);
            f->parent = outer;
            if (sc < 0) { free(tmp); free(tmp_sets); return -1; }
            for (int j = 0; j < sc; j++) {
                if (count >= MAX_OR_EXPANSION) {
                    diag_error(f->match_loc,
                        "or-pattern expands to too many combinations; simplify the pattern");
                    free(tmp);
                    free(tmp_sets);
                    return -1;
                }
                DA_APPEND(tmp, count, cap, sub[j]);
                if (sets) DA_APPEND(tmp_sets, set_count, set_cap, altset_union(a, own, sub_sets[j]));
            }
        }
        *out = arena_dup(a, tmp, count, sizeof(Pattern *));
        if (sets) *sets = arena_dup(a, tmp_sets, count, sizeof(AltSet));
        free(tmp);
        free(tmp_sets);
        return count;
    }
    case PAT_SOME:
    case PAT_OK:
    case PAT_ERR: {   /* all single-inner (some_pat) shapes flatten alike */
        if (!pat->some_pat.inner) break;
        Pattern **inners;
        int ic = flatten_or_pattern(f, pat->some_pat.inner, &inners, sets);
        if (ic < 0) return -1;
        if (ic == 1 && inners[0] == pat->some_pat.inner) break;
        *out = arena_alloc(a, sizeof(Pattern *) * (size_t)ic);
        for (int i = 0; i < ic; i++) {
            Pattern *np = arena_alloc(a, sizeof(Pattern));
            np->kind = pat->kind;
            np->loc = pat->loc;
            np->some_pat.inner = inners[i];
            (*out)[i] = np;
        }
        return ic;   /* *sets: the inner's, one per result */
    }
    case PAT_VARIANT: {
        if (!pat->variant.payload) break;
        Pattern **inners;
        int ic = flatten_or_pattern(f, pat->variant.payload, &inners, sets);
        if (ic < 0) return -1;
        if (ic == 1 && inners[0] == pat->variant.payload) break;
        *out = arena_alloc(a, sizeof(Pattern *) * (size_t)ic);
        for (int i = 0; i < ic; i++) {
            Pattern *np = arena_alloc(a, sizeof(Pattern));
            np->kind = PAT_VARIANT;
            np->loc = pat->loc;
            np->variant.variant = pat->variant.variant;
            np->variant.payload = inners[i];
            (*out)[i] = np;
        }
        return ic;
    }
    case PAT_STRUCT: {
        int nf = pat->struc.field_count;
        Pattern **subs = arena_alloc(a, sizeof(Pattern *) * (size_t)(nf > 0 ? nf : 1));
        for (int i = 0; i < nf; i++) subs[i] = pat->struc.fields[i].pattern;
        Pattern **combos;
        int total = flatten_product(f, subs, nf, &combos, sets);
        if (total < 0) return -1;
        if (total == 0) break;
        Pattern **result = arena_alloc(a, sizeof(Pattern *) * (size_t)total);
        for (int n = 0; n < total; n++) {
            FieldPattern *new_fields = arena_alloc(a, sizeof(FieldPattern) * (size_t)nf);
            for (int i = 0; i < nf; i++) {
                new_fields[i] = pat->struc.fields[i];
                new_fields[i].pattern = combos[n * nf + i];
            }
            Pattern *np = arena_alloc(a, sizeof(Pattern));
            np->kind = PAT_STRUCT;
            np->loc = pat->loc;
            np->struc.fields = new_fields;
            np->struc.field_count = nf;
            result[n] = np;
        }
        *out = result;
        return total;
    }
    case PAT_TUPLE: {
        int nf = pat->tuple_pat.pattern_count;
        Pattern **combos;
        int total = flatten_product(f, pat->tuple_pat.patterns, nf, &combos, sets);
        if (total < 0) return -1;
        if (total == 0) break;
        Pattern **result = arena_alloc(a, sizeof(Pattern *) * (size_t)total);
        for (int n = 0; n < total; n++) {
            Pattern *np = arena_alloc(a, sizeof(Pattern));
            np->kind = PAT_TUPLE;
            np->loc = pat->loc;
            np->tuple_pat.patterns = combos + n * nf;
            np->tuple_pat.pattern_count = nf;
            np->tuple_pat.resolved_types = pat->tuple_pat.resolved_types;
            result[n] = np;
        }
        *out = result;
        return total;
    }
    }
    /* Or-free: the pattern itself, built from no alternatives. */
    *out = arena_alloc(a, sizeof(Pattern *));
    (*out)[0] = pat;
    if (sets) *sets = arena_alloc(a, sizeof(AltSet));
    return 1;
}

/* Enumerate all constructors for a type. Returns count, fills ctors array.
 * Returns -1 if the type has infinite/non-enumerable constructors. */
static int type_ctors_list(CheckCtx *ctx, Type *type, Ctor **out) {
    Arena *a = ctx->arena;
    type = resolve_type(ctx, type);
    if (!type) { *out = NULL; return -1; }
    if (type->kind == TYPE_BOOL) {
        *out = arena_alloc(a, 2 * sizeof(Ctor));
        (*out)[0] = (Ctor){ .kind = CTOR_TRUE, .arity = 0 };
        (*out)[1] = (Ctor){ .kind = CTOR_FALSE, .arity = 0 };
        return 2;
    }
    if (type->kind == TYPE_OPTION) {
        *out = arena_alloc(a, 2 * sizeof(Ctor));
        (*out)[0] = (Ctor){ .kind = CTOR_SOME, .arity = 1 };
        (*out)[1] = (Ctor){ .kind = CTOR_NONE, .arity = 0 };
        return 2;
    }
    if (type->kind == TYPE_RESULT) {
        *out = arena_alloc(a, 2 * sizeof(Ctor));
        (*out)[0] = (Ctor){ .kind = CTOR_OK,  .arity = 1 };
        (*out)[1] = (Ctor){ .kind = CTOR_ERR, .arity = 1 };
        return 2;
    }
    if (type->kind == TYPE_UNION) {
        int n = type->unio.variant_count;
        *out = arena_alloc(a, n * sizeof(Ctor));
        for (int i = 0; i < n; i++) {
            (*out)[i] = (Ctor){
                .kind = CTOR_VARIANT,
                .name = type->unio.variants[i].name,
                .arity = type->unio.variants[i].payload ? 1 : 0,
            };
        }
        return n;
    }
    if (type->kind == TYPE_ENUM) {
        /* A closed set: one arity-0 constructor per variant. Names and values
         * correspond one to one (duplicates of either are compile errors). */
        int n = type->enu.variant_count;
        *out = arena_alloc(a, n * sizeof(Ctor));
        for (int i = 0; i < n; i++) {
            (*out)[i] = (Ctor){
                .kind = CTOR_VARIANT,
                .name = type->enu.variants[i].name,
                .arity = 0,
            };
        }
        return n;
    }
    if (type->kind == TYPE_STRUCT) {
        *out = arena_alloc(a, sizeof(Ctor));
        (*out)[0] = (Ctor){
            .kind = CTOR_STRUCT,
            .name = type->struc.name,
            .arity = type->struc.field_count,
        };
        return 1;
    }
    *out = NULL;
    return -1;
}

/* Get the sub-types for a constructor applied to a type.
 * Uses CheckCtx to resolve stub types (struct field types may be unresolved). */
static TypeRow ctor_sub_types(CheckCtx *ctx, Ctor *ctor, Type *type) {
    TypeRow r = {0};
    switch (ctor->kind) {
    case CTOR_SOME:
        if (type && type->kind == TYPE_OPTION) {
            r.len = 1;
            r.elems = arena_alloc(ctx->arena, sizeof(Type*));
            r.elems[0] = resolve_type(ctx, type->option.inner);
        }
        break;
    case CTOR_OK:
        if (type && type->kind == TYPE_RESULT) {
            r.len = 1;
            r.elems = arena_alloc(ctx->arena, sizeof(Type*));
            r.elems[0] = resolve_type(ctx, type->result.inner);
        }
        break;
    case CTOR_ERR:
        /* The err payload is the i32 code */
        r.len = 1;
        r.elems = arena_alloc(ctx->arena, sizeof(Type*));
        r.elems[0] = type_int32();
        break;
    case CTOR_NONE:
    case CTOR_TRUE:
    case CTOR_FALSE:
    case CTOR_INT_LIT:
    case CTOR_CHAR_LIT:
    case CTOR_STRING_LIT:
        break;
    case CTOR_VARIANT: {
        const UnionVariant *v = type_union_variant(type, ctor->name);
        if (v && v->payload) {
            r.len = 1;
            r.elems = arena_alloc(ctx->arena, sizeof(Type*));
            r.elems[0] = resolve_type(ctx, v->payload);
        }
        break;
    }
    case CTOR_STRUCT:
        if (type && type->kind == TYPE_STRUCT) {
            r.len = type->struc.field_count;
            r.elems = arena_alloc(ctx->arena, r.len * sizeof(Type*));
            for (int i = 0; i < r.len; i++)
                r.elems[i] = resolve_type(ctx, type->struc.fields[i].type);
        }
        break;
    }
    return r;
}

/* Build a new TypeRow: ctor_sub_types ++ types[1..] */
static TypeRow types_specialize(CheckCtx *ctx, TypeRow *types, Ctor *ctor, Type *col_type) {
    TypeRow sub = ctor_sub_types(ctx, ctor, col_type);
    int new_len = sub.len + types->len - 1;
    TypeRow r;
    r.len = new_len;
    r.elems = arena_alloc(ctx->arena, new_len * sizeof(Type*));
    for (int i = 0; i < sub.len; i++)
        r.elems[i] = sub.elems[i];
    for (int i = 1; i < types->len; i++)
        r.elems[sub.len + i - 1] = types->elems[i];
    return r;
}

/* Whether a row's head is matched by constructor c (a wildcard always is). */
static bool row_head_admits(PatRow *row, Ctor *c) {
    MatPat *first = &row->elems[0];
    return first->is_wildcard || ctor_eq(&first->ctor, c);
}

/* Specialize the matrix by constructor c */
static PatMatrix specialize(Arena *a, PatMatrix *mat, Ctor *c) {
    /* Each input row yields at most one output row; count them first so a
       selective specialization allocates only what it keeps. */
    int count = 0;
    for (int r = 0; r < mat->row_count; r++)
        if (row_head_admits(&mat->rows[r], c)) count++;
    PatRow *rows = arena_alloc(a, (size_t)count * sizeof(PatRow));
    int new_cols = c->arity + mat->col_count - 1;

    int out = 0;
    for (int r = 0; r < mat->row_count; r++) {
        if (!row_head_admits(&mat->rows[r], c)) continue;
        MatPat *first = &mat->rows[r].elems[0];
        PatRow *row = &rows[out++];
        row->id = mat->rows[r].id;
        row->len = new_cols;
        row->elems = arena_alloc(a, (size_t)new_cols * sizeof(MatPat));
        /* A wildcard head expands into arity wildcards (zero-filled
           MatPats, so only the flag needs setting). */
        for (int i = 0; i < c->arity; i++) {
            if (first->is_wildcard) row->elems[i] = matpat_wild();
            else row->elems[i] = first->sub[i];
        }
        for (int i = 1; i < mat->col_count; i++)
            row->elems[c->arity + i - 1] = mat->rows[r].elems[i];
    }

    return (PatMatrix){ .rows = rows, .row_count = count, .col_count = new_cols };
}

static PatMatrix default_matrix(Arena *a, PatMatrix *mat) {
    int count = 0;
    for (int r = 0; r < mat->row_count; r++)
        if (mat->rows[r].elems[0].is_wildcard) count++;
    PatRow *rows = arena_alloc(a, (size_t)count * sizeof(PatRow));
    int new_cols = mat->col_count - 1;

    int out = 0;
    for (int r = 0; r < mat->row_count; r++) {
        if (!mat->rows[r].elems[0].is_wildcard) continue;
        PatRow *row = &rows[out++];
        row->id = mat->rows[r].id;
        row->len = new_cols;
        row->elems = mat->rows[r].elems + 1;   /* rows are never written after building */
    }

    return (PatMatrix){ .rows = rows, .row_count = count, .col_count = new_cols };
}

/* Collect the set of constructors appearing in column 0 of the matrix */
static int collect_head_ctors(Arena *a, PatMatrix *mat, Ctor **out) {
    int count = 0, cap = 0;
    *out = NULL;
    for (int r = 0; r < mat->row_count; r++) {
        MatPat *first = &mat->rows[r].elems[0];
        if (first->is_wildcard) continue;
        /* Check if already in the set */
        bool found = false;
        for (int i = 0; i < count; i++) {
            if (ctor_eq(&(*out)[i], &first->ctor)) { found = true; break; }
        }
        if (!found) {
            /* Grow arena-side so this scratch is reclaimed with the AST arena. */
            if (count >= cap) {
                cap = cap ? cap * 2 : 8;
                Ctor *n = arena_alloc(a, sizeof(Ctor) * (size_t)cap);
                if (count) memcpy(n, *out, sizeof(Ctor) * (size_t)count);
                *out = n;
            }
            (*out)[count++] = first->ctor;
        }
    }
    return count;
}

/* Find witness: returns NULL if exhaustive, or a witness PatRow if not */
static PatRow *find_witness(CheckCtx *ctx, PatMatrix *mat, TypeRow *types) {
    Arena *a = ctx->arena;
    if (types->len == 0) {
        if (mat->row_count > 0) return NULL; /* exhaustive */
        /* Non-exhaustive: empty witness */
        PatRow *w = arena_alloc(a, sizeof(PatRow));
        w->len = 0;
        w->elems = NULL;
        return w;
    }

    Type *col_type = types->elems[0];

    /* Collect constructors in column 0 */
    Ctor *head_ctors = NULL;
    int head_count = collect_head_ctors(a, mat, &head_ctors);

    /* Get all constructors for this type */
    Ctor *all_ctors = NULL;
    int all_count = type_ctors_list(ctx, col_type, &all_ctors);

    /* Whether the head constructors form a complete signature */
    Ctor *missing = first_missing_ctor(all_ctors, all_count, head_ctors, head_count);
    bool complete = all_count >= 0 && !missing;

    if (complete) {
        /* Complete signature: check each constructor */
        for (int ci = 0; ci < all_count; ci++) {
            Ctor *c = &all_ctors[ci];
            PatMatrix sm = specialize(a, mat, c);
            TypeRow st = types_specialize(ctx, types, c, col_type);
            PatRow *w = find_witness(ctx, &sm, &st);
            if (w) {
                /* Reconstruct: wrap first `arity` elements in c, prepend to rest */
                int arity = c->arity;
                PatRow *result = arena_alloc(a, sizeof(PatRow));
                result->len = 1 + (w->len - arity);
                result->elems = arena_alloc(a, result->len * sizeof(MatPat));
                /* Build the constructor pattern from witness sub-patterns */
                result->elems[0].is_wildcard = false;
                result->elems[0].ctor = *c;
                if (arity > 0) {
                    result->elems[0].sub = arena_alloc(a, arity * sizeof(MatPat));
                    for (int i = 0; i < arity; i++)
                        result->elems[0].sub[i] = w->elems[i];
                } else {
                    result->elems[0].sub = NULL;
                }
                /* Copy remaining */
                for (int i = arity; i < w->len; i++)
                    result->elems[i - arity + 1] = w->elems[i];
                return result;
            }
        }
        return NULL; /* all constructors exhaustive */
    } else {
        /* Incomplete signature: check default matrix */
        PatMatrix dm = default_matrix(a, mat);
        TypeRow dt;
        dt.len = types->len - 1;
        dt.elems = types->elems + 1;
        PatRow *w = find_witness(ctx, &dm, &dt);
        if (w) {
            PatRow *result = arena_alloc(a, sizeof(PatRow));
            result->len = 1 + w->len;
            result->elems = arena_alloc(a, result->len * sizeof(MatPat));
            /* Copy rest */
            for (int i = 0; i < w->len; i++)
                result->elems[i + 1] = w->elems[i];

            if (all_count < 0) {
                /* Infinite type: wildcard */
                result->elems[0] = matpat_wild();
            } else {
                result->elems[0].is_wildcard = false;
                result->elems[0].ctor = *missing;
                if (missing->arity > 0) {
                    result->elems[0].sub = arena_alloc(a, missing->arity * sizeof(MatPat));
                    for (int i = 0; i < missing->arity; i++)
                        result->elems[0].sub[i] = matpat_wild();
                } else {
                    result->elems[0].sub = NULL;
                }
            }
            return result;
        }
        return NULL;
    }
}

/* Find the deepest interesting witness pattern: dig through structs (single
 * constructor) and option/variant wrappers to find the leaf that the user
 * needs to handle. */
static MatPat *find_interesting_witness(CheckCtx *ctx, MatPat *w, Type *type, Type **out_type) {
    type = resolve_type(ctx, type);
    if (w->is_wildcard) { *out_type = type; return w; }
    if (w->ctor.kind == CTOR_STRUCT && type && type->kind == TYPE_STRUCT) {
        /* Look inside struct for the interesting non-wildcard sub-pattern */
        for (int i = 0; i < w->ctor.arity; i++) {
            if (!w->sub[i].is_wildcard) {
                Type *field_type = resolve_type(ctx, type->struc.fields[i].type);
                return find_interesting_witness(ctx, &w->sub[i], field_type, out_type);
            }
        }
    }
    /* Dig through some(inner): the interesting part is inside */
    if (w->ctor.kind == CTOR_SOME && w->ctor.arity == 1 && !w->sub[0].is_wildcard) {
        Type *inner = (type && type->kind == TYPE_OPTION) ? type->option.inner : NULL;
        return find_interesting_witness(ctx, &w->sub[0], inner, out_type);
    }
    /* Dig through ok(inner) likewise; err's payload is always the i32 code */
    if (w->ctor.kind == CTOR_OK && w->ctor.arity == 1 && !w->sub[0].is_wildcard) {
        Type *inner = (type && type->kind == TYPE_RESULT) ? type->result.inner : NULL;
        return find_interesting_witness(ctx, &w->sub[0], inner, out_type);
    }
    if (w->ctor.kind == CTOR_ERR && w->ctor.arity == 1 && !w->sub[0].is_wildcard)
        return find_interesting_witness(ctx, &w->sub[0], type_int32(), out_type);
    /* Dig through variant(payload) likewise */
    if (w->ctor.kind == CTOR_VARIANT && w->ctor.arity == 1 && !w->sub[0].is_wildcard) {
        const UnionVariant *v = type_union_variant(type, w->ctor.name);
        return find_interesting_witness(ctx, &w->sub[0], v ? v->payload : NULL, out_type);
    }
    *out_type = type;
    return w;
}

/* Report a non-exhaustive match based on witness */
static void report_witness(CheckCtx *ctx, SrcLoc loc, MatPat *witness, Type *subj_type) {
    /* For struct witnesses, dig into sub-patterns for a meaningful error */
    Type *witness_type = subj_type;
    MatPat *interesting = find_interesting_witness(ctx, witness, subj_type, &witness_type);

    if (interesting->is_wildcard) {
        diag_error(loc,
            "non-exhaustive match: add a wildcard '_' pattern or binding to cover all cases");
        return;
    }
    switch (interesting->ctor.kind) {
    case CTOR_TRUE:
        diag_error(loc, "non-exhaustive match: missing 'true' case for bool");
        break;
    case CTOR_FALSE:
        diag_error(loc, "non-exhaustive match: missing 'false' case for bool");
        break;
    case CTOR_SOME:
        diag_error(loc, "non-exhaustive match: missing 'some' case for option type");
        break;
    case CTOR_NONE:
        diag_error(loc, "non-exhaustive match: missing 'none' case for option type");
        break;
    case CTOR_OK:
        diag_error(loc, "non-exhaustive match: missing 'ok' case for result type");
        break;
    case CTOR_ERR:
        diag_error(loc, "non-exhaustive match: missing 'err' case for result type");
        break;
    case CTOR_VARIANT:
        if (witness_type && witness_type->kind == TYPE_UNION)
            diag_error(loc, "non-exhaustive match: missing variant '%s' of union '%s'",
                interesting->ctor.name, type_name(witness_type));
        else if (witness_type && witness_type->kind == TYPE_ENUM)
            diag_error(loc, "non-exhaustive match: missing variant '%s' of enum '%s'",
                interesting->ctor.name, type_name(witness_type));
        else
            diag_error(loc, "non-exhaustive match: missing variant '%s'",
                interesting->ctor.name);
        break;
    case CTOR_STRUCT:
    case CTOR_INT_LIT:
    case CTOR_CHAR_LIT:
    case CTOR_STRING_LIT:
        diag_error(loc,
            "non-exhaustive match: add a wildcard '_' pattern or binding to cover all cases");
        break;
    }
}

/* Reachability over a whole match in one pass. The matrix holds every arm's
 * rows in source order; arm_of and guarded describe each row id. */
typedef struct {
    bool *reached;          /* per row id */
    const int *arm_of;      /* per row id */
    const bool *guarded;    /* per arm */
    const bool *or_binds;   /* per arm: alternatives in its pattern bind names */
} ReachState;

/* Mark the rows some value selects. Specializing by every constructor of the
 * column (and, when the column's constructors are not all present, taking
 * the default matrix for the rest) partitions the values; once the rows
 * left are all wildcards, each matches every value of its part, so the first
 * is selected there. A guarded row can fall through to the rows after it.
 * Those of its own arm give the guard the same values, and so take nothing it
 * refused, unless the arm's alternatives bind. The dual of
 * find_witness, which stops at the first part no row matches. */
static void mark_reached_rows(CheckCtx *ctx, ReachState *rs, PatMatrix *mat, TypeRow *types) {
    Arena *a = ctx->arena;
    /* The first unguarded row of wildcards takes every value of this part,
     * so no row after it is selected here; when every row up to it is
     * wildcards, no column needs splitting. */
    int end = mat->row_count;
    bool all_wild = true, all_reached = true;
    for (int r = 0; r < mat->row_count; r++) {
        bool wild = true;
        for (int c = 0; c < mat->rows[r].len && wild; c++)
            wild = mat->rows[r].elems[c].is_wildcard;
        all_wild = all_wild && wild;
        all_reached = all_reached && rs->reached[mat->rows[r].id];
        if (wild && !rs->guarded[rs->arm_of[mat->rows[r].id]]) { end = r + 1; break; }
    }
    if (end == 0 || all_reached) return;
    PatMatrix live = *mat;
    live.row_count = end;
    mat = &live;
    if (all_wild || mat->col_count == 0 || types->len == 0) {
        int fell_from = -1;   /* the guarded arm that fell through */
        for (int r = 0; r < mat->row_count; r++) {
            int id = mat->rows[r].id, arm = rs->arm_of[id];
            if (arm == fell_from && !rs->or_binds[arm]) continue;
            rs->reached[id] = true;
            if (!rs->guarded[arm]) return;
            fell_from = arm;
        }
        return;
    }
    Type *col_type = types->elems[0];
    Ctor *head_ctors = NULL;
    int head_count = collect_head_ctors(a, mat, &head_ctors);
    Ctor *all_ctors = NULL;
    int all_count = type_ctors_list(ctx, col_type, &all_ctors);
    bool complete = all_count >= 0 &&
                    !first_missing_ctor(all_ctors, all_count, head_ctors, head_count);
    Ctor *split = complete ? all_ctors : head_ctors;
    int split_count = complete ? all_count : head_count;
    for (int i = 0; i < split_count; i++) {
        PatMatrix sm = specialize(a, mat, &split[i]);
        TypeRow st = types_specialize(ctx, types, &split[i], col_type);
        mark_reached_rows(ctx, rs, &sm, &st);
    }
    if (!complete) {
        PatMatrix dm = default_matrix(a, mat);
        TypeRow dt = { .elems = types->elems + 1, .len = types->len - 1 };
        mark_reached_rows(ctx, rs, &dm, &dt);
    }
}

/* Whether a pattern holds a parse-error or unresolved placeholder. Each stands
 * in as a wildcard, so judging reachability against it would only cascade
 * from the error already reported. */
static bool pattern_has_placeholder(Pattern *p) {
    if (!p) return false;
    switch (p->kind) {
    case PAT_ERROR:
    case PAT_CONST_PATH:
        return true;
    case PAT_SOME:
    case PAT_OK:
    case PAT_ERR:
        return pattern_has_placeholder(p->some_pat.inner);
    case PAT_VARIANT:
        return pattern_has_placeholder(p->variant.payload);
    case PAT_STRUCT:
        for (int i = 0; i < p->struc.field_count; i++)
            if (pattern_has_placeholder(p->struc.fields[i].pattern)) return true;
        return false;
    case PAT_TUPLE:
        for (int i = 0; i < p->tuple_pat.pattern_count; i++)
            if (pattern_has_placeholder(p->tuple_pat.patterns[i])) return true;
        return false;
    case PAT_OR:
        for (int i = 0; i < p->or_pat.alt_count; i++)
            if (pattern_has_placeholder(p->or_pat.alts[i])) return true;
        return false;
    default:
        return false;
    }
}

/* Set *found when an or-pattern in p has alternatives that bind names. */
static void find_binding_or(Pattern *p, void *found) {
    if (p->kind == PAT_OR && pattern_binds(p)) *(bool *)found = true;
    else pattern_for_each_child(p, find_binding_or, found);
}

/* Whether some value matches both patterns. */
static bool matpats_overlap(MatPat *x, MatPat *y) {
    if (x->is_wildcard || y->is_wildcard) return true;
    if (!ctor_eq(&x->ctor, &y->ctor)) return false;
    for (int i = 0; i < x->ctor.arity; i++)
        if (!matpats_overlap(&x->sub[i], &y->sub[i])) return false;
    return true;
}

/* Whether some value matches two of the n one-column rows. */
static bool rows_overlap(PatRow *rows, int n) {
    for (int i = 0; i < n; i++)
        for (int j = 0; j < i; j++)
            if (matpats_overlap(&rows[i].elems[0], &rows[j].elems[0])) return true;
    return false;
}

/* Check a match's arms as a whole: every arm, and every or-pattern
   alternative at any depth, must be reachable, and the unguarded arms must be
   exhaustive. `judge_reachability` is false when an arm's pattern reported an
   error, which would make the reachability verdicts cascades.

   Each arm contributes one row per or-free pattern in flatten_or_pattern's
   cartesian product, in order. An arm is unreachable when no value selects
   any of its rows; an alternative, when no selected row was built from it
   (reported only for the outermost such alternative, since everything inside
   one is unreachable with it).

   An arm with a `when` guard does not cover its shape, since the guard may be
   false at runtime: values fall through it (mark_reached_rows), and the
   exhaustiveness matrix holds only the unguarded arms' rows. When a value may
   match several of its rows, the arm keeps them as `tries`. */
static void check_match_patterns(CheckCtx *ctx, Expr *e, Type *subj_type,
                                 bool judge_reachability) {
    Arena *a = ctx->arena;
    int arm_count = e->match_expr.arm_count;
    for (int i = 0; judge_reachability && i < arm_count; i++)
        if (pattern_has_placeholder(e->match_expr.arms[i].pattern)) judge_reachability = false;

    /* Flatten every arm; row ids index rows, arm_of and the per-arm tables. */
    PatRow *rows = NULL;
    int *arm_of = NULL;
    int row_count = 0, row_cap = 0, arm_of_cap = 0, arm_of_count = 0;
    int *first_row = arena_alloc(a, sizeof(int) * (size_t)(arm_count + 1));
    AltSet **arm_sets = arena_alloc(a, sizeof(AltSet *) * (size_t)arm_count);
    OrAlt **arm_alts = arena_alloc(a, sizeof(OrAlt *) * (size_t)arm_count);
    int *arm_alt_count = arena_alloc(a, sizeof(int) * (size_t)arm_count);
    bool *guarded = arena_alloc(a, sizeof(bool) * (size_t)arm_count);
    bool *or_binds = arena_alloc(a, sizeof(bool) * (size_t)arm_count);
    for (int i = 0; i < arm_count; i++) {
        MatchArm *arm = &e->match_expr.arms[i];
        guarded[i] = arm->guard != NULL;
        find_binding_or(arm->pattern, &or_binds[i]);
        first_row[i] = row_count;
        Flattener f = { .ctx = ctx, .match_loc = e->loc, .track = judge_reachability,
                        .parent = -1 };
        Pattern **flats;
        int fc = flatten_or_pattern(&f, arm->pattern, &flats,
                                    f.track ? &arm_sets[i] : NULL);
        if (fc < 0) {
            for (int k = 0; k < i; k++) free(arm_alts[k]);
            free(f.alts);
            free(rows);
            free(arm_of);
            return;
        }
        arm_alts[i] = f.alts;
        arm_alt_count[i] = f.alt_count;
        for (int j = 0; j < fc; j++) {
            PatRow row = { .len = 1, .elems = arena_alloc(a, sizeof(MatPat)), .id = row_count };
            row.elems[0] = pat_to_matpat(ctx, flats[j], subj_type);
            DA_APPEND(rows, row_count, row_cap, row);
            DA_APPEND(arm_of, arm_of_count, arm_of_cap, i);
        }
        arm->tries = NULL;
        if (guarded[i] && rows_overlap(rows + first_row[i], fc)) {
            arm->tries = flats;
            arm->try_count = fc;
        }
    }
    first_row[arm_count] = row_count;

    TypeRow types = { .len = 1, .elems = arena_alloc(a, sizeof(Type *)) };
    types.elems[0] = subj_type;

    if (judge_reachability) {
        ReachState rs = { .reached = arena_alloc(a, sizeof(bool) * (size_t)(row_count + 1)),
                          .arm_of = arm_of, .guarded = guarded,
                          .or_binds = or_binds };
        PatMatrix all = { .rows = rows, .row_count = row_count, .col_count = 1 };
        mark_reached_rows(ctx, &rs, &all, &types);
        for (int i = 0; i < arm_count; i++) {
            MatchArm *arm = &e->match_expr.arms[i];
            int n_alts = arm_alt_count[i];
            bool *alt_reached = arena_alloc(a, sizeof(bool) * (size_t)(n_alts + 1));
            bool arm_reached = false;
            for (int r = first_row[i]; r < first_row[i + 1]; r++) {
                if (!rs.reached[r]) continue;
                arm_reached = true;
                AltSet *set = &arm_sets[i][r - first_row[i]];
                for (int k = 0; k < set->count; k++) alt_reached[set->ids[k]] = true;
            }
            if (!arm_reached) {
                diag_error(arm->pattern->loc,
                    "unreachable match arm: the arms before it match every value it matches");
                continue;
            }
            for (int k = 0; k < n_alts; k++) {
                int outer = arm_alts[i][k].parent;
                if (!alt_reached[k] && (outer < 0 || alt_reached[outer]))
                    diag_error(arm_alts[i][k].pat->loc,
                        "unreachable or-pattern alternative: the alternatives and arms "
                        "before it match every value it matches");
            }
        }
    }

    /* Exhaustiveness: the unguarded arms' rows alone. */
    int unguarded = 0;
    for (int r = 0; r < row_count; r++)
        if (!guarded[arm_of[r]]) rows[unguarded++] = rows[r];
    PatMatrix mat = { .rows = rows, .row_count = unguarded, .col_count = 1 };
    PatRow *witness = find_witness(ctx, &mat, &types);
    if (witness && witness->len > 0) {
        report_witness(ctx, e->loc, &witness->elems[0], subj_type);
    } else if (witness) {
        /* A one-column matrix never yields an empty witness; report anyway */
        diag_error(e->loc,
            "non-exhaustive match: add a wildcard '_' pattern or binding to cover all cases");
    }
    for (int i = 0; i < arm_count; i++) free(arm_alts[i]);
    free(rows);
    free(arm_of);
}

/* Whether a value may be a compile-time constant: literals, constants
 * (decl_is_static), type properties and operators over them. Judged before folding
 * so that folding never reports (a mutable binding, say) on an operand that
 * was never meant as a constant. Used where a constant is treated specially
 * but not required: an asm input, a bit field's value. */
static bool may_fold_const(Expr *e) {
    switch (e->kind) {
    case EXPR_INT_LIT: case EXPR_CHAR_LIT: case EXPR_BOOL_LIT:
        return true;
    case EXPR_UNARY_PREFIX:
        return (e->unary_prefix.op == TOK_MINUS || e->unary_prefix.op == TOK_TILDE) &&
               may_fold_const(e->unary_prefix.operand);
    case EXPR_CAST:
        return may_fold_const(e->cast.operand);
    case EXPR_BINARY:
        return may_fold_const(e->binary.left) && may_fold_const(e->binary.right);
    case EXPR_IDENT: {
        Symbol *s = e->ident.resolved_sym;
        return s && decl_is_static(s->decl) && !s->decl->let.is_mut;
    }
    case EXPR_FIELD: {
        if (e->field.is_type_property) return true;
        Symbol *s = e->field.resolved_member;
        return s && s->kind == DECL_LET && s->decl && s->decl->kind == DECL_LET &&
               !s->decl->let.is_mut;
    }
    default:
        return false;
    }
}

/* What keeps `t` from being an asm operand's type, or NULL when it may be
 * one. An output may not be bool or an enum, for bit_cast's reason: an
 * instruction is not trusted to produce one of their few valid values. */
static const char *asm_type_problem(Type *t, bool output) {
    if (type_is_integer(t) || type_is_float(t) || t->kind == TYPE_POINTER ||
        t->kind == TYPE_ANY_PTR || type_is_bits_struct(t))
        return NULL;
    if (t->kind == TYPE_BOOL || t->kind == TYPE_ENUM)
        return output ? "an asm output cannot be %s: an instruction is not trusted to "
                        "produce one of its valid values; take an integer and convert it"
                      : NULL;
    if (t->kind == TYPE_TYPE_VAR)
        return "an asm operand needs a concrete type, not the type variable %s";
    return "an asm operand must be an integer, float, pointer or bit-layout struct "
           "(and an input may also be bool or an enum), got %s";
}

/* Whether every alternative of an asm constraint accepts only an immediate:
 * GCC's generic `i` and `n` and the machine-defined integer ranges `I`
 * through `P` (on x86 `N` is 0..255, `I` 0..31), with modifiers. `Nd`, `ri`
 * and `g` can also take a register or memory, so they don't qualify. */
static bool asm_constraint_immediate_only(const char *s, int n) {
    bool any = false;
    for (int i = 0; i < n; i++) {
        if (strchr("inIJKLMNOP", s[i])) any = true;
        else if (!strchr("&%?!*#, ", s[i])) return false;
    }
    return any;
}

/* Whether an asm input is a compile-time constant the C compiler can use as
 * an immediate: a literal, a module constant, an enum variant, a C constant,
 * size_of, align_of, a type property, a const type parameter, or operators
 * over them. The first name that is none of these is stored to `*culprit`. */
static bool asm_const_input(Expr *e, Expr **culprit) {
    switch (e->kind) {
    case EXPR_INT_LIT: case EXPR_CHAR_LIT: case EXPR_BOOL_LIT:
    case EXPR_SIZE_OF: case EXPR_ALIGN_OF:
        return true;
    case EXPR_TYPE_VAR_REF:
        return e->type_var_ref.is_const_param;
    case EXPR_GUARD:
        return asm_const_input(e->guard.body, culprit);
    case EXPR_CAST:
        return asm_const_input(e->cast.operand, culprit);
    case EXPR_UNARY_PREFIX:
        return (e->unary_prefix.op == TOK_MINUS || e->unary_prefix.op == TOK_TILDE ||
                e->unary_prefix.op == TOK_BANG) &&
               asm_const_input(e->unary_prefix.operand, culprit);
    case EXPR_BINARY:
        return const_binary_op_supported(e->binary.op) &&
               asm_const_input(e->binary.left, culprit) &&
               asm_const_input(e->binary.right, culprit);
    case EXPR_IDENT: {
        Symbol *s = e->ident.resolved_sym;
        Decl *d = s ? s->decl : NULL;
        if (d && d->kind == DECL_EXTERN && d->ext.type && d->ext.type->kind != TYPE_FUNC)
            return true;
        if (decl_is_static(d) && !d->let.is_mut)
            return true;
        if (!*culprit) *culprit = e;
        return false;
    }
    case EXPR_FIELD: {
        if (e->field.is_type_property || e->field.is_extern_const) return true;
        if (e->field.is_variant_constructor && e->type && e->type->kind == TYPE_ENUM)
            return true;
        Symbol *s = e->field.resolved_member;
        if (s && s->kind == DECL_LET && s->decl && s->decl->kind == DECL_LET &&
            !s->decl->let.is_mut)
            return true;
        if (!*culprit && s && s->decl && s->decl->kind == DECL_LET) *culprit = e;
        return false;
    }
    default:
        return false;
    }
}

/* asm(template..., out(c, T), inout(c, e), in(c, e), clobber(r)): the
 * operands in GCC's numbering order, constraints written without their
 * direction prefix, and the value: void, the one output, or a tuple of the
 * outputs in written order. */
static Type *check_asm(CheckCtx *ctx, Expr *e) {
    int n = e->asm_expr.op_count;
    Type **outs = arena_alloc(ctx->arena, sizeof(Type*) * (size_t)(n > 0 ? n : 1));
    int nout = 0;
    bool bad = false;
    int phase = 0;
    for (int i = 0; i < n; i++) {
        AsmOperand *op = &e->asm_expr.ops[i];
        int ph = op->kind == ASM_IN ? 1 : op->kind == ASM_CLOBBER ? 2 : 0;
        if (ph < phase) {
            diag_error(op->loc, "asm operands go in GCC's order: out and inout, then in, "
                "then clobber; this %s operand follows an %s operand",
                op->kind == ASM_OUT ? "out" : op->kind == ASM_INOUT ? "inout" : "in",
                phase == 1 ? "in" : "clobber");
            bad = true;
        } else {
            phase = ph;
        }
        if (op->text && op->text_len == 0) {
            diag_error(op->loc, op->kind == ASM_CLOBBER ? "asm clobber names no register"
                                                        : "asm constraint is empty");
            bad = true;
        } else if (op->text && op->kind != ASM_CLOBBER &&
                   (op->text[0] == '=' || op->text[0] == '+')) {
            diag_error(op->loc, "write the asm constraint without its '%c': %s supplies "
                "the direction", op->text[0],
                op->kind == ASM_IN ? "an in operand is an input and" : "the operand kind");
            bad = true;
        } else if (op->kind == ASM_CLOBBER && op->text &&
                   ((op->text_len == 6 && memcmp(op->text, "memory", 6) == 0) ||
                    (op->text_len == 2 && memcmp(op->text, "cc", 2) == 0))) {
            diag_error(op->loc, "redundant clobber(\"%.*s\"): every asm already clobbers "
                "\"memory\" and \"cc\"", op->text_len, op->text);
            bad = true;
        }
        Type *t = NULL;
        if (op->kind == ASM_OUT) {
            t = op->type = resolve_type(ctx, op->type);
        } else if (op->kind == ASM_INOUT || op->kind == ASM_IN) {
            t = check_operand(ctx, op->value);
        }
        if (!t) continue;
        if (type_is_error(t)) { bad = true; continue; }
        const char *why = asm_type_problem(t, op->kind != ASM_IN);
        if (why) {
            diag_error(op->kind == ASM_OUT ? op->loc : op->value->loc, why, type_name(t));
            bad = true;
            continue;
        }
        Expr *culprit = NULL;
        if (op->kind == ASM_IN && op->value->kind != EXPR_INT_LIT &&
            asm_const_input(op->value, &culprit)) {
            /* A constant input is passed as a literal, which an immediate
             * constraint ("i", "n", the N of "Nd") requires even at -O0. A
             * module constant is folded in even when the rest (an enum
             * variant, size_of) stays for the backend, which reads those as
             * constants but not a module constant's storage. */
            int errs_before = diag_error_count();
            Expr *f = const_fold_expr(ctx, op->value);
            if (diag_error_count() != errs_before) { bad = true; continue; }
            if (f && (f->kind == EXPR_INT_LIT || f->kind == EXPR_BOOL_LIT)) {
                Expr *c = arena_alloc(ctx->arena, sizeof(Expr));
                *c = *f;
                c->loc = op->value->loc;
                c->type = t;
                if (c->kind == EXPR_INT_LIT) c->int_lit.lit_type = t;
                op->value = c;
            } else if (f) {
                op->value = f;
            }
        }
        if (op->text && op->kind != ASM_CLOBBER &&
            asm_constraint_immediate_only(op->text, op->text_len)) {
            /* The C compiler would reject these too, but in the generated
             * code ("impossible constraint in 'asm'"), not at the operand. */
            if (op->kind != ASM_IN) {
                diag_error(op->loc, "an %s operand cannot have the constraint \"%.*s\": "
                    "it accepts only an immediate, and an instruction cannot write one",
                    op->kind == ASM_OUT ? "out" : "inout", op->text_len, op->text);
                bad = true;
                continue;
            }
            if (!asm_const_input(op->value, &culprit)) {
                const char *name = NULL, *why = NULL;
                if (culprit) {
                    Symbol *cs = culprit->kind == EXPR_IDENT ? culprit->ident.resolved_sym
                                                             : culprit->field.resolved_member;
                    Decl *d = cs ? cs->decl : NULL;
                    name = culprit->kind == EXPR_IDENT ? culprit->ident.name : culprit->field.name;
                    if (d && d->kind == DECL_LET && d->let.is_mut)
                        why = "is mutable";
                    else if (culprit->kind == EXPR_IDENT && culprit->ident.is_local)
                        why = "is a local value";
                    else if (d && d->kind == DECL_LET && !decl_is_static(d))
                        why = "is a session binding, set when it is entered";
                }
                if (why)
                    diag_error(op->value->loc, "the asm constraint \"%.*s\" takes only a "
                        "compile-time constant; '%s' %s", op->text_len, op->text, name, why);
                else
                    diag_error(op->value->loc, "the asm constraint \"%.*s\" takes only a "
                        "compile-time constant: a literal, a constant, an enum "
                        "variant, size_of, a type property, or operators over them",
                        op->text_len, op->text);
                bad = true;
                continue;
            }
        }
        if (op->kind != ASM_IN) outs[nout++] = t;
    }
    if (bad) return poison(e);
    if (nout == 0) e->type = type_void();
    else if (nout == 1) e->type = outs[0];
    else e->type = resolve_type(ctx, type_tuple(ctx->arena, outs, nout));
    return e->type;
}

static Type *check_match(CheckCtx *ctx, Expr *e) {
    Type *subj_type = check_expr(ctx, e->match_expr.subject);
    reject_unknown_value(ctx, e->match_expr.subject);
    if (ctx->inferring && type_is_error(e->match_expr.subject->type)) subj_type = type_error();
    subj_type = resolve_type(ctx, subj_type);
    /* Update the subject's type to the resolved type so codegen can access it */
    e->match_expr.subject->type = subj_type;

    /* The subject is a value position: codegen binds it to a temporary, and
     * `void _subj0 = ...;` is not C. `match (n = 5) with` reaches this too,
     * since assignment is void. */
    if (subj_type->kind == TYPE_VOID) {
        diag_error(e->match_expr.subject->loc,
            "cannot match on a void expression");
        return poison(e);
    }
    if (subj_type->kind == TYPE_NEVER) {
        diag_error(e->match_expr.subject->loc, "cannot match on an expression that "
            "has no value (type never): every path through it diverges");
        return poison(e);
    }

    if (e->match_expr.arm_count == 0) {
        diag_error(e->loc, "match expression has no arms");
        return poison(e);
    }

    Type *result_type = NULL;
    Provenance result_prov = PROV_UNKNOWN, result_elem_prov = PROV_UNKNOWN;

    bool patterns_clean = true;   /* no arm's pattern reported an error */
    bool arm_failed = false;      /* an arm's value is an error, already reported */
    for (int i = 0; i < e->match_expr.arm_count; i++) {
        MatchArm *arm = &e->match_expr.arms[i];
        Pattern *pat = arm->pattern;

        /* Create a new scope for pattern bindings */
        Scope *arm_scope = scope_new(ctx->arena, ctx->scope);
        Scope *saved = ctx->scope;
        ctx->scope = arm_scope;

        /* Check the pattern and introduce its bindings. The arm scope is
         * fresh and holds only this pattern's bindings, so a repeated name in
         * it is a duplicate binding. A pattern binding names a piece of the
         * subject, so it inherits the subject's provenance: returning p from
         * `match some(&x) with | some(p) -> p` is rejected as `some(&x)!` is. */
        ProvPair saved_bind = ctx->bind_prov;
        ctx->bind_prov = prov_of(e->match_expr.subject);
        int errs = diag_error_count();
        check_match_pattern(ctx, pat, subj_type);
        bind_unbound_after_error(ctx, pat, errs);
        if (ctx->inferring && type_is_error(subj_type)) bind_pattern_poison(pat, ctx);
        if (diag_error_count() > errs) patterns_clean = false;
        ctx->bind_prov = saved_bind;
        check_dup_bindings(arm_scope, 0, "pattern");
        for (int bi = 0; bi < arm_scope->local_count; bi++)
            arm_scope->locals[bi].kind = BIND_PATTERN;

        /* Type-check the optional `when` guard in the arm scope, so
           destructured pattern bindings are visible. Guard must be bool. */
        if (arm->guard) {
            Type *guard_type = check_expr(ctx, arm->guard);
            if (!type_is_error(guard_type) && guard_type->kind != TYPE_BOOL) {
                diag_error(arm->guard->loc,
                    "'when' guard must be bool, got %s",
                    type_name(guard_type));
            }
        }

        /* Type-check arm body */
        Type *arm_type = check_block(ctx, arm->body, arm->body_count, /*tail_used=*/true);
        Provenance arm_prov = PROV_UNKNOWN, arm_elem_prov = PROV_UNKNOWN;
        if (arm->body_count > 0) {
            arm_prov = arm->body[arm->body_count - 1]->prov;
            arm_elem_prov = arm->body[arm->body_count - 1]->elem_prov;
        }
        ctx->scope = saved;

        if (type_is_error(arm_type)) {
            arm_failed = true;
            continue;
        }

        if (!result_type || type_is_error(result_type)) {
            /* First arm (may be `never` if it diverges; a concrete arm overtakes
               it on a later iteration via unify_branch). */
            result_type = arm_type;
            result_prov = arm_prov;
            result_elem_prov = arm_elem_prov;
        } else {
            Type *unified = unify_branch(result_type, arm_type);
            if (!unified) {
                diag_error(arm->loc, "match arms have different types: %s vs %s",
                    type_name(result_type), type_name(arm_type));
            } else {
                /* A diverging (never) arm carries no value: when it overtakes a
                   prior never result, adopt its provenance; otherwise merge only
                   value-producing arms. */
                if (type_is_never(result_type) && !type_is_never(arm_type)) {
                    result_prov = arm_prov;
                    result_elem_prov = arm_elem_prov;
                } else if (!type_is_never(arm_type)) {
                    result_prov = merge_prov(result_prov, arm_prov);
                    result_elem_prov = merge_prov(result_elem_prov, arm_elem_prov);
                }
                result_type = unified;
            }
        }
    }

    /* ---- Reachability and exhaustiveness ---- */
    if (!type_is_error(subj_type)) {
        check_match_patterns(ctx, e, subj_type, patterns_clean);
    }

    /* Beside a failed arm, arms that all diverge do not make the match do so. */
    if (arm_failed && result_type &&
        (type_is_never(result_type) || type_is_unresolved(result_type)))
        result_type = NULL;
    e->type = result_type ? result_type : type_error();
    e->prov = result_prov;
    e->elem_prov = result_elem_prov;
    return e->type;
}

/* ---- Const-expr fold for module-level let initializers ----
 *
 * When a module-level let's init contains EXPR_IDENT references to other
 * module-level const-expr lets, fold substitutes the referenced values so
 * codegen sees only literal forms.  On success the caller overwrites
 * d->let.init with the folded tree.
 *
 * The per-decl state machine is UNVISITED -> (VISITING ->) DONE | FAILED:
 * DONE caches the folded value for later refs; FAILED short-circuits
 * retries when the target's init isn't a const-expr. VISITING is only an
 * infinite-recursion guard: a real cycle in FC source is reported earlier by
 * the on-demand type-check cycle detector (`circular dependency: 'X' depends
 * on itself`), which walks the same ident paths, so seeing VISITING here is
 * an internal error. */

enum {
    CONST_FOLD_UNVISITED = 0,
    CONST_FOLD_VISITING  = 1,
    CONST_FOLD_DONE      = 2,
    CONST_FOLD_FAILED    = 3,
};


/* Replace a constant's initializer with its folded form. */
static void set_folded_init(Decl *d, Expr *folded) {
    if (!d->let.written_init) d->let.written_init = d->let.init;
    d->let.init = folded;
    d->let.const_fold_value = folded;
    d->let.const_fold_state = CONST_FOLD_DONE;
}

/* Fold constant `d`'s initializer (decl_is_static), once: the result (or the failure) is
 * recorded on the declaration. Returns the folded initializer, or NULL when it
 * is not a constant expression. */
static Expr *fold_static_let(CheckCtx *ctx, Decl *d) {
    switch (d->let.const_fold_state) {
    case CONST_FOLD_DONE:   return d->let.const_fold_value;
    case CONST_FOLD_FAILED: return NULL;
    case CONST_FOLD_VISITING:
        /* Unreachable: the type-check cycle detector reports any cycle
         * first (see above). */
        diag_fatal(d->loc, "internal: const-fold reentered let '%s' (missed type-level cycle)",
                   d->let.name);
    default: break;
    }
    d->let.const_fold_state = CONST_FOLD_VISITING;
    Expr *folded = const_fold_expr(ctx, d->let.init);
    if (!folded || !is_const_expr(folded)) {
        d->let.const_fold_state = CONST_FOLD_FAILED;
        return NULL;
    }
    set_folded_init(d, folded);
    return folded;
}

static Type *arg_copy_type(CheckCtx *ctx, Type *t, const ArgCopy *as) {
    if (!t || as->count == 0 || !type_contains_type_var(t)) return t;
    Type *s = type_substitute(ctx->arena, t, as->vars, as->bindings, as->count);
    return type_contains_type_var(s) ? s : resolve_generic_types_in_ret(ctx, s);
}

static Type **arg_copy_types(CheckCtx *ctx, Type **types, int count, const ArgCopy *as) {
    Type **out = arena_dup(ctx->arena, types, count, sizeof *types);
    for (int i = 0; i < count; i++) out[i] = arg_copy_type(ctx, types[i], as);
    return out;
}

static Expr *arg_copy_node(CheckCtx *ctx, Expr *src, const ArgCopy *as) {
    Expr *n = arena_alloc(ctx->arena, sizeof(Expr));
    *n = *src;
    n->loc = as->loc;
    if (prov_is_stack(n->prov)) n->prov = prov_stack_at(as->loop_level);
    if (prov_is_stack(n->elem_prov)) n->elem_prov = prov_stack_at(as->loop_level);
    n->type = arg_copy_type(ctx, src->type, as);
    switch (src->kind) {
    case EXPR_CAST:      n->cast.target = arg_copy_type(ctx, src->cast.target, as); break;
    case EXPR_DEFAULT:
        n->default_expr.target = arg_copy_type(ctx, src->default_expr.target, as);
        break;
    case EXPR_SIZE_OF:
        n->size_of_expr.target = arg_copy_type(ctx, src->size_of_expr.target, as);
        break;
    case EXPR_ALIGN_OF:
        n->align_of_expr.target = arg_copy_type(ctx, src->align_of_expr.target, as);
        break;
    case EXPR_ERR:       n->err_expr.target = arg_copy_type(ctx, src->err_expr.target, as); break;
    case EXPR_ARRAY_LIT:
        n->array_lit.elem_type = arg_copy_type(ctx, src->array_lit.elem_type, as);
        break;
    case EXPR_SLICE_LIT:
        n->slice_lit.elem_type = arg_copy_type(ctx, src->slice_lit.elem_type, as);
        break;
    case EXPR_FIELD:
        n->field.type_args = arg_copy_types(ctx, src->field.type_args,
                                            src->field.type_arg_count, as);
        break;
    case EXPR_CALL:
        n->call.type_args = arg_copy_types(ctx, src->call.type_args,
                                           src->call.type_arg_count, as);
        break;
    default: break;
    }
    return n;
}

/* A property of the callee's type variable (`'a.max`) is one of the type it
 * stands for at the call, or of the caller's own type variable. */
static void arg_copy_type_property(CheckCtx *ctx, Expr *n, const ArgCopy *as) {
    Expr *var = n->field.object;
    for (int i = 0; i < as->count; i++) {
        if (as->vars[i] != var->type_var_ref.name) continue;
        Expr *o = arena_alloc(ctx->arena, sizeof(Expr));
        *o = *var;
        o->loc = as->loc;
        Type *t = as->bindings[i];
        if (t->kind == TYPE_TYPE_VAR) {
            o->type_var_ref.name = t->type_var.name;
        } else {
            memset(&o->ident, 0, sizeof o->ident);
            o->kind = EXPR_IDENT;
            o->ident.name = arena_sprintf(ctx->arena, "%s", type_name(t));
            n->field.codegen_name = type_property_c(t, n->field.name);
            n->field.is_type_property = true;
        }
        n->field.object = o;
        return;
    }
}

/* What a call that leaves an argument out passes for `lambda`, a part of its
 * default that uses type variables: the instance of the generic function it
 * stands for that the call's types make. In a generic body those may be the
 * caller's own variables, and monomorphization makes the instance. */
static Expr *default_fn_inst(CheckCtx *ctx, Expr *lambda, const ArgCopy *as) {
    Symbol *fn = lambda->func.default_fn;
    int n = fn->type_param_count;
    Type **args = arena_alloc(ctx->arena, sizeof(Type *) * (size_t)n);
    for (int i = 0; i < n; i++)
        args[i] = arg_copy_type(ctx, type_type_var(ctx->arena, fn->type_params[i]), as);
    Expr *e = arena_alloc(ctx->arena, sizeof(Expr));
    *e = fn_inst_expr(ctx, fn, args, arg_copy_type(ctx, lambda->type, as), as->loc);
    return e;
}

/* The same for an instance the default names. */
static Expr *fn_inst_copy(CheckCtx *ctx, Expr *src, const ArgCopy *as) {
    Expr *e = arena_alloc(ctx->arena, sizeof(Expr));
    *e = fn_inst_expr(ctx, src->fn_inst.sym,
        arg_copy_types(ctx, src->fn_inst.type_args, src->fn_inst.type_arg_count, as),
        arg_copy_type(ctx, src->type, as), as->loc);
    return e;
}

static Expr *clone_node(CheckCtx *ctx, Expr *src, const ArgCopy *as) {
    return as ? arg_copy_node(ctx, src, as) : copy_if_changed(ctx, src, true);
}

/* Clone an Expr subtree for const-expr substitution.  Aggregate nodes are
 * freshly allocated so mutable per-node codegen state is not aliased across
 * substitution sites. A slice literal is the exception in what it names: the
 * copy is the same slice as the constant it came from, so it shares that
 * literal's backing (backing_of) instead of getting one of its own, and a
 * write through either is seen through both. With `as`, the copy is an
 * argument for one call (ArgCopy), which is an expression written there: every
 * node is its own, slice literals and their backing included. */
static Expr *const_clone_expr(CheckCtx *ctx, Expr *src, const ArgCopy *as) {
    if (!src) return NULL;
    switch (src->kind) {
    case EXPR_INT_LIT:
    case EXPR_FLOAT_LIT:
    case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT:
    case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT:
    case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF:
    case EXPR_DEFAULT:
        return as ? arg_copy_node(ctx, src, as) : src;
    case EXPR_FIELD: {  /* extern-const, no-payload variant ctor, static function */
        if (!as) return src;
        Expr *n = arg_copy_node(ctx, src, as);
        if (src->field.object->kind == EXPR_TYPE_VAR_REF)
            arg_copy_type_property(ctx, n, as);
        return n;
    }
    case EXPR_IDENT:    /* static function: a constant name for its code */
        if (!as) return src;
        /* A local name for a function is one only where it is in scope. */
        if (src->ident.is_local && src->ident.static_fn)
            return const_clone_expr(ctx, src->ident.static_fn, as);
        return arg_copy_node(ctx, src, as);
    case EXPR_FUNC:   /* non-capturing lambda: one function, however often named */
        return as && src->func.default_fn ? default_fn_inst(ctx, src, as) : src;
    case EXPR_FN_INST:
        return as ? fn_inst_copy(ctx, src, as) : src;
    case EXPR_UNARY_PREFIX: {
        Expr *n = clone_node(ctx, src, as);
        n->unary_prefix.operand = const_clone_expr(ctx, src->unary_prefix.operand, as);
        return n;
    }
    case EXPR_BINARY: {
        Expr *n = clone_node(ctx, src, as);
        n->binary.left  = const_clone_expr(ctx, src->binary.left, as);
        n->binary.right = const_clone_expr(ctx, src->binary.right, as);
        return n;
    }
    case EXPR_CAST: {
        Expr *n = clone_node(ctx, src, as);
        n->cast.operand = const_clone_expr(ctx, src->cast.operand, as);
        return n;
    }
    case EXPR_STRUCT_LIT: {
        Expr *n = clone_node(ctx, src, as);
        int fc = src->struct_lit.field_count;
        if (fc > 0) {
            FieldInit *fields = arena_alloc(ctx->arena, sizeof(FieldInit) * (size_t)fc);
            for (int i = 0; i < fc; i++) {
                fields[i] = src->struct_lit.fields[i];
                fields[i].value = const_clone_expr(ctx, src->struct_lit.fields[i].value, as);
            }
            n->struct_lit.fields = fields;
        }
        return n;
    }
    case EXPR_TUPLE_LIT: {
        Expr *n = clone_node(ctx, src, as);
        int ec = src->tuple_lit.elem_count;
        if (ec > 0) {
            Expr **elems = arena_alloc(ctx->arena, sizeof(Expr*) * (size_t)ec);
            for (int i = 0; i < ec; i++)
                elems[i] = const_clone_expr(ctx, src->tuple_lit.elems[i], as);
            n->tuple_lit.elems = elems;
        }
        return n;
    }
    case EXPR_ARRAY_LIT: {
        Expr *n = clone_node(ctx, src, as);
        n->array_lit.codegen_backing_name = NULL;
        if (as) {   /* an argument's literal is one of its own */
            n->array_lit.size_expr = const_clone_expr(ctx, src->array_lit.size_expr, as);
            int ec = src->array_lit.elem_count;
            n->array_lit.elems = arena_dup(ctx->arena, src->array_lit.elems, ec, sizeof(Expr *));
            for (int i = 0; i < ec; i++)
                n->array_lit.elems[i] = const_clone_expr(ctx, src->array_lit.elems[i], as);
            return n;
        }
        n->array_lit.backing_of = src->array_lit.backing_of ? src->array_lit.backing_of : src;
        return n;
    }
    case EXPR_SLICE_LIT: {
        Expr *n = clone_node(ctx, src, as);
        n->slice_lit.ptr_expr = const_clone_expr(ctx, src->slice_lit.ptr_expr, as);
        n->slice_lit.len_expr = const_clone_expr(ctx, src->slice_lit.len_expr, as);
        return n;
    }
    case EXPR_SOME: {
        Expr *n = clone_node(ctx, src, as);
        n->some_expr.value = const_clone_expr(ctx, src->some_expr.value, as);
        return n;
    }
    case EXPR_OK: {
        Expr *n = clone_node(ctx, src, as);
        n->ok_expr.value = const_clone_expr(ctx, src->ok_expr.value, as);
        return n;
    }
    case EXPR_ERR: {
        Expr *n = clone_node(ctx, src, as);
        n->err_expr.code = const_clone_expr(ctx, src->err_expr.code, as);
        return n;
    }
    case EXPR_CALL: {
        Expr *n = clone_node(ctx, src, as);
        int ac = src->call.arg_count;
        if (ac > 0) {
            Expr **args = arena_alloc(ctx->arena, sizeof(Expr*) * (size_t)ac);
            for (int i = 0; i < ac; i++)
                args[i] = const_clone_expr(ctx, src->call.args[i], as);
            n->call.args = args;
        }
        return n;
    }

    case EXPR_TYPE_VAR_REF: {   /* a const parameter: what the call binds it to */
        if (!as) return src;
        Type *b = arg_copy_type(ctx, type_type_var(ctx->arena, src->type_var_ref.name), as);
        if (b->kind == TYPE_CONST_INT)
            return const_make_int(ctx, src->type, (uint64_t)b->const_int.value, as->loc);
        Expr *n = arg_copy_node(ctx, src, as);
        if (b->kind == TYPE_TYPE_VAR) n->type_var_ref.name = b->type_var.name;
        return n;
    }

    /* const_fold_expr produces none of these, so a module constant never
     * holds one. */
    case EXPR_UNARY_POSTFIX:
    case EXPR_INDEX:
    case EXPR_SLICE:
    case EXPR_IF:
    case EXPR_MATCH:
    case EXPR_LOOP:
    case EXPR_FOR:
    case EXPR_BREAK:
    case EXPR_CONTINUE:
    case EXPR_RETURN:
    case EXPR_BLOCK:
    case EXPR_ALLOC:
    case EXPR_FREE:
    case EXPR_BIT_CAST:
    case EXPR_HASH:
    case EXPR_ENUM_OF:
    case EXPR_INTERP_STRING:
    case EXPR_ASSIGN:
    case EXPR_ERROR_NAME:
    case EXPR_DEREF_FIELD:
    case EXPR_LET:
    case EXPR_LET_DESTRUCT:
    case EXPR_ASSERT:
    case EXPR_STATIC_ASSERT:
    case EXPR_DEFER:
    case EXPR_IGNORE:
    case EXPR_YIELD:
    case EXPR_YIELD_ALL:
    case EXPR_ATOMIC_LOAD:
    case EXPR_ATOMIC_STORE:
    case EXPR_ATOMIC_RMW:
    case EXPR_ASM:
    case EXPR_GUARD:
    case EXPR_ERROR:
        break;
    }
    diag_fatal(src->loc, "internal: const_clone_expr given a non-constant node (kind=%d)",
               src->kind);
}

/* ---- Compile-time evaluation of fixed-width scalar const expressions ----
 *
 * Evaluates a folded integer/bool subexpression to a single literal node so
 * module-member initializers (which must be valid C file-scope constants) can
 * use operations that would otherwise emit runtime checks, notably integer
 * division/modulo, whose codegen is a by-zero abort statement-expression that
 * is not a constant initializer. Only fixed-width types (i8..u64, bool)
 * are evaluated: isize/usize widths are target-defined and float folding is
 * left to the C compiler, so those return NULL and the tree is kept.
 * The results must match what codegen computes at runtime, so the operators
 * are evaluated by const_binary_op (types.c), which the context-free const
 * evaluator shares. */


/* Read a folded expr as a fixed-width int/bool/char literal value, or fail
 * (isize/usize, float, or non-literal operands are not host-evaluable). */
static bool const_read_scalar(Expr *e, ConstScalar *out) {
    switch (e->kind) {
    case EXPR_INT_LIT: {
        int w = type_fixed_int_bits(e->int_lit.lit_type);
        if (w == 0) return false;  /* isize/usize: defer to target compiler */
        bool s = type_is_signed(e->int_lit.lit_type);
        out->val = const_mask_extend(e->int_lit.value, w, s);
        out->width = w;
        out->is_signed = s;
        return true;
    }
    case EXPR_BOOL_LIT:
        out->val = e->bool_lit.value ? 1 : 0;
        out->width = 8;
        out->is_signed = false;
        return true;
    case EXPR_CHAR_LIT:
        out->val = e->char_lit.value;
        out->width = 8;
        out->is_signed = false;
        return true;
    default:
        return false;
    }
}

static Expr *const_make_int(CheckCtx *ctx, Type *t, uint64_t v, SrcLoc loc) {
    Expr *n = arena_alloc(ctx->arena, sizeof(Expr));
    n->kind = EXPR_INT_LIT;
    n->loc = loc;
    n->type = t;
    n->int_lit.value = v;
    n->int_lit.lit_type = t;
    n->int_lit.out_of_range = false;
    n->int_lit.negative = type_is_signed(t) && (int64_t)v < 0;
    return n;
}

static Expr *const_make_bool(CheckCtx *ctx, Type *t, bool v, SrcLoc loc) {
    Expr *n = arena_alloc(ctx->arena, sizeof(Expr));
    n->kind = EXPR_BOOL_LIT;
    n->loc = loc;
    n->type = t;
    n->bool_lit.value = v;
    return n;
}

/* Fold a static integer type property (i32.min, u8.max, i16.bits, ...)
 * to a host literal so it can take part in compile-time evaluation (integer
 * division/modulo, comparisons, and reuse from other const initializers).
 * Returns NULL for properties whose value is not a fixed-width host constant:
 * float properties (min/max/nan/..., left to the C compiler) and the
 * target-defined isize/usize width. Those still pass the const-expr check and
 * emit their C macro unchanged. */
static Expr *const_fold_type_property(CheckCtx *ctx, Expr *e) {
    if (!e->field.is_type_property) return NULL;
    /* Enum count: the variant count is a compile-time i32. The enum may be
     * named by a bare ident (`mode.count`) or reached through a module
     * component (`gfx.mode.count`), where the object is itself an
     * EXPR_FIELD; reading the object's type rather than its node shape
     * folds every spelling. */
    if (type_enum_count_is(e->field.object->type, e->field.name)) {
        return const_make_int(ctx, type_int32(),
            (uint64_t)e->field.object->type->enu.variant_count, e->loc);
    }
    if (e->field.object->kind != EXPR_IDENT) return NULL;
    Type *t = type_from_name(e->field.object->ident.name,
                             (int)strlen(e->field.object->ident.name));
    if (!t) return NULL;
    int w = type_fixed_int_bits(t);  /* 0 for floats and isize/usize */
    const char *prop = e->field.name;

    if (strcmp(prop, "bits") == 0) {
        if (w == 0) return NULL;  /* isize/usize width is target-defined */
        return const_make_int(ctx, type_int32(), (uint64_t)w, e->loc);
    }
    if (w == 0) return NULL;  /* float min/max/etc. and isize/usize min/max */
    bool s = type_is_signed(t);
    uint64_t v;
    if (strcmp(prop, "min") == 0)
        v = s ? ((uint64_t)1 << (w - 1)) : 0;
    else if (strcmp(prop, "max") == 0)
        v = s ? (((uint64_t)1 << (w - 1)) - 1) : ~(uint64_t)0;
    else
        return NULL;
    return const_make_int(ctx, t, const_mask_extend(v, w, s), e->loc);
}

/* Try to evaluate a node whose children have already been const-folded to a
 * single literal.  Returns the literal, or NULL if the node is not evaluable
 * (caller keeps the folded tree).  Emits a diagnostic for compile-time
 * division by zero. */
static Expr *try_eval_const(CheckCtx *ctx, Expr *e) {
    if (!e || !e->type) return NULL;
    switch (e->kind) {
    case EXPR_UNARY_PREFIX: {
        TokenKind op = e->unary_prefix.op;
        ConstScalar a;
        if (!const_read_scalar(e->unary_prefix.operand, &a)) return NULL;
        bool is_bool = op == TOK_BANG;
        if (is_bool && e->type->kind != TYPE_BOOL) return NULL;
        int w = is_bool ? 1 : type_fixed_int_bits(e->type);
        if (w == 0) return NULL;
        uint64_t r;
        if (const_unary_op(op, a.val, w, !is_bool && type_is_signed(e->type), &r) != CONST_OP_OK)
            return NULL;
        return is_bool ? const_make_bool(ctx, e->type, r != 0, e->loc)
                       : const_make_int(ctx, e->type, r, e->loc);
    }
    case EXPR_CAST: {
        /* A non-fixed-int target (bool/char/float/isize/usize) is left for C. */
        ConstScalar a;
        uint64_t r;
        if (!const_read_scalar(e->cast.operand, &a) ||
            !const_cast_value(e->cast.target, a.val, &r))
            return NULL;
        return const_make_int(ctx, e->cast.target, r, e->loc);
    }
    case EXPR_BINARY: {
        TokenKind op = e->binary.op;
        ConstScalar a, b;
        if (!const_read_scalar(e->binary.left, &a)) return NULL;
        if (!const_read_scalar(e->binary.right, &b)) return NULL;
        /* A comparison is made at its operands' (shared, post-widening) type,
         * read from the left; everything else at the node's own type. */
        bool is_bool = const_op_yields_bool(op);
        if (is_bool && e->type->kind != TYPE_BOOL) return NULL;
        int w = is_bool ? a.width : type_fixed_int_bits(e->type);
        if (w == 0) return NULL;
        bool s = is_bool ? a.is_signed : type_is_signed(e->type);
        uint64_t r;
        switch (const_binary_op(op, a.val, b.val, w, s, &r)) {
        case CONST_OP_OK:
            break;
        case CONST_OP_DIV_ZERO:
            diag_error(e->loc, "division by zero in constant expression");
            return NULL;
        case CONST_OP_UNSUPPORTED:
            return NULL;
        }
        return is_bool ? const_make_bool(ctx, e->type, r != 0, e->loc)
                       : const_make_int(ctx, e->type, r, e->loc);
    }
    default:
        return NULL;
    }
}

/* Fold each of `n` expressions: `xs` itself when none changed, else a new arena
 * array. Sets *failed (and returns NULL) when one is not constant. */
static Expr **fold_list(CheckCtx *ctx, Expr **xs, int n, bool *failed) {
    Expr **out = xs;
    for (int i = 0; i < n; i++) {
        Expr *v = const_fold_expr(ctx, xs[i]);
        if (!v) { *failed = true; return NULL; }
        if (v == xs[i]) continue;
        if (out == xs) out = arena_dup(ctx->arena, xs, n, sizeof *xs);
        out[i] = v;
    }
    return out;
}

/* A constant's fixed-array field is emitted as a C array initializer. That can
 * only be filled from a slice literal's elements or a string literal's bytes
 * (or zeroed, for an empty slice), and there is no run time in which the
 * length check of an ordinary copy could abort, so the check is made here.
 * `v` is the folded value of field `fi` of struct literal `lit`. */
static bool const_fixed_array_init_ok(Expr *lit, const FieldInit *fi, Expr *v) {
    Type *st = lit->type;
    if (!st || st->kind != TYPE_STRUCT) return true;
    Type *ft = struct_field_type(st, fi->name);
    if (!ft || ft->kind != TYPE_FIXED_ARRAY || ft->fixed_array.size_ref) return true;
    if (v->kind == EXPR_DEFAULT) return true;   /* the empty slice */
    int64_t len;
    if (v->kind == EXPR_STRING_LIT) {
        len = decode_str_lit(v->string_lit.value, v->string_lit.length, NULL);
    } else if (v->kind == EXPR_ARRAY_LIT) {
        Expr *size = v->array_lit.size_expr;
        len = size && size->kind == EXPR_INT_LIT
            ? (int64_t)size->int_lit.value : v->array_lit.elem_count;
    } else {
        diag_error(fi->value->loc,
            "fixed-array field '%s' of a constant must be initialized by a "
            "slice or string literal", fi->name);
        return false;
    }
    if (len > ft->fixed_array.size) {
        diag_error(fi->value->loc,
            "slice of length %lld overflows fixed-array field '%s' (%s)",
            (long long)len, fi->name, type_name(ft));
        return false;
    }
    return true;
}

/* A literal index's value, or false when `ix` does not fold to one. */
static bool fold_const_index(CheckCtx *ctx, Expr *ix, Expr **lit, int64_t *value) {
    Expr *v = const_fold_expr(ctx, ix);
    ConstScalar cs;
    if (!v || v->kind != EXPR_INT_LIT || !const_read_scalar(v, &cs)) return false;
    if (!cs.is_signed && cs.val > (uint64_t)INT64_MAX) *value = INT64_MAX;
    else *value = (int64_t)cs.val;
    *lit = v;
    return true;
}

/* The value at a path into a constant (`cfg.tables[1]`): the constant's folded
 * initializer, taken apart by fields and elements. NULL when the path leaves
 * what the initializer spells, after reporting what reads a variable. */
static Expr *fold_const_path_value(CheckCtx *ctx, Expr *e) {
    e = (Expr *)skip_guards(e);
    if (e->kind == EXPR_IDENT || (e->kind == EXPR_FIELD && e->field.resolved_member))
        return const_fold_expr(ctx, e);
    if (e->kind == EXPR_FIELD && !e->field.fixed_array_type) {
        Expr *v = fold_const_path_value(ctx, e->field.object);
        if (!v || v->kind != EXPR_STRUCT_LIT) return NULL;
        for (int i = 0; i < v->struct_lit.field_count; i++)
            if (v->struct_lit.fields[i].name == e->field.name) return v->struct_lit.fields[i].value;
        return NULL;
    }
    if (e->kind == EXPR_INDEX) {
        Expr *v = fold_const_path_value(ctx, e->index.object);
        Expr *lit;
        int64_t i;
        if (!v || !fold_const_index(ctx, e->index.index, &lit, &i) || i < 0) return NULL;
        if (v->kind == EXPR_ARRAY_LIT && i < v->array_lit.elem_count) return v->array_lit.elems[i];
        if (v->kind == EXPR_TUPLE_LIT && i < v->tuple_lit.elem_count) return v->tuple_lit.elems[i];
    }
    return NULL;
}

/* A place in a global, folded to the form const_address accepts, or NULL. An
 * element of a constant slice becomes an element of that slice's literal, so
 * the address is in its backing array. */
static Expr *fold_const_place(CheckCtx *ctx, Expr *place) {
    Expr *p = (Expr *)skip_guards(place);
    if (const_place_global(p)) return p;
    if (p->kind == EXPR_FIELD && !p->field.resolved_member && !p->field.fixed_array_type &&
        p->field.object->type && p->field.object->type->kind == TYPE_STRUCT) {
        Expr *o = fold_const_place(ctx, p->field.object);
        if (!o) return NULL;
        Expr *n = copy_if_changed(ctx, p, o != p->field.object);
        n->field.object = o;
        return n;
    }
    if (p->kind != EXPR_INDEX) return NULL;
    Expr *lit;
    int64_t i;
    if (!fold_const_index(ctx, p->index.index, &lit, &i)) return NULL;
    Expr *obj = (Expr *)skip_guards(p->index.object);
    Expr *o;
    if (obj->type && obj->type->kind == TYPE_STRUCT && obj->type->struc.is_tuple) {
        o = fold_const_place(ctx, obj);
    } else if (obj->kind == EXPR_FIELD && obj->field.fixed_array_type && !obj->field.resolved_member) {
        int64_t n = 0;
        type_fixed_array_size(obj->field.fixed_array_type, &n);
        if (i < 0 || i >= n) {
            diag_error(p->index.index->loc, "index %lld is out of range for %s",
                       (long long)i, type_name(obj->field.fixed_array_type));
            return NULL;
        }
        Expr *inner = fold_const_place(ctx, obj->field.object);
        if (!inner) return NULL;
        o = copy_if_changed(ctx, obj, inner != obj->field.object);
        o->field.object = inner;
    } else if (obj->type && obj->type->kind == TYPE_SLICE) {
        /* Which elements a slice reaches is its value: the slice literal of a
         * constant. */
        o = fold_const_path_value(ctx, obj);
        if (!o || o->kind != EXPR_ARRAY_LIT || !o->array_lit.size_expr ||
            o->array_lit.size_expr->kind != EXPR_INT_LIT)
            return NULL;
        int64_t n = (int64_t)o->array_lit.size_expr->int_lit.value;
        if (i < 0 || i >= n) {
            diag_error(p->index.index->loc, "index %lld is out of range for a slice of "
                       "length %lld", (long long)i, (long long)n);
            return NULL;
        }
    } else {
        return NULL;
    }
    if (!o) return NULL;
    Expr *n = copy_if_changed(ctx, p, true);
    n->index.object = o;
    n->index.index = lit;
    return n;
}

/* A constant option or result, folded to the literal `e` that builds it,
 * widened to `target` without changing its bits: built as a `target` in the
 * first place, since C has no constant that converts one struct to another.
 * NULL when `e` is no such literal. */
static Expr *retype_const_wrapper(CheckCtx *ctx, Expr *e, Type *target) {
    if (!e->type || e->type->kind != target->kind ||
        (target->kind != TYPE_OPTION && target->kind != TYPE_RESULT) ||
        !type_widen_repr_preserving(e->type, target))
        return NULL;
    Expr *n = arena_alloc(ctx->arena, sizeof(Expr));
    *n = *e;
    n->type = target;
    Expr **payload = NULL;
    switch (e->kind) {
    case EXPR_SOME:    payload = &n->some_expr.value; break;
    case EXPR_OK:      payload = &n->ok_expr.value; break;
    case EXPR_ERR:     n->err_expr.target = target->result.inner; break;
    case EXPR_DEFAULT: n->default_expr.target = target; break;
    default:           return NULL;
    }
    Type *inner = target->kind == TYPE_OPTION ? target->option.inner : target->result.inner;
    if (payload && *payload && !type_eq((*payload)->type, inner)) {
        Expr *w = retype_const_wrapper(ctx, *payload, inner);
        *payload = w ? w : wrap_widen(ctx, *payload, inner);
    }
    return n;
}

/* Recursively fold an Expr in const-expr position. Returns the folded tree
 * (same pointer if no substitution) or NULL on failure. NULL is silent for
 * most kinds (the caller reports the generic "must be a constant
 * expression"); a specific diagnostic is emitted for a reference to a mutable
 * binding, division by zero, a negative or over-capacity slice-literal len, a
 * fixed-array field initializer that overflows or is not a slice literal, and a
 * some()/err() payload that would need a runtime guard. */
static Expr *const_fold_expr(CheckCtx *ctx, Expr *e) {
    if (!e) return e;
    switch (e->kind) {
    case EXPR_INT_LIT:
    case EXPR_FLOAT_LIT:
    case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT:
    case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT:
    case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF:
    case EXPR_DEFAULT:
        return e;
    case EXPR_TYPE_VAR_REF:
        /* A const parameter is a constant of each instance. */
        return e->type_var_ref.is_const_param ? e : NULL;
    case EXPR_FN_INST:
        return e;
    case EXPR_FUNC:
        /* A lambda's code is a constant; a capture is not. */
        return e->func.capture_count == 0 ? e : NULL;
    case EXPR_IDENT: {
        /* A static function's name is a constant: its code. */
        if (fn_static_target(e)) return e;
        Symbol *s = e->ident.resolved_sym;
        if (!s || !decl_is_static(s->decl))
            return NULL;
        if (s->decl->let.is_mut) {
            diag_error(e->loc,
                "cannot reference mutable binding '%s' in constant expression",
                e->ident.name);
            return NULL;
        }
        Expr *folded = fold_static_let(ctx, s->decl);
        return folded ? const_clone_expr(ctx, folded, NULL) : NULL;
    }
    case EXPR_UNARY_PREFIX: {
        /* An address in a global is fixed when the program is built, and its
         * value is not read. A global that is not a constant expression
         * reports that at its own declaration. */
        if (e->unary_prefix.op == TOK_AMP) {
            if (fn_static_target(e->unary_prefix.operand)) return e;
            Expr *place = fold_const_place(ctx, e->unary_prefix.operand);
            if (!place) return NULL;
            Expr *node = copy_if_changed(ctx, e, place != e->unary_prefix.operand);
            node->unary_prefix.operand = place;
            return node;
        }
        Expr *op = const_fold_expr(ctx, e->unary_prefix.operand);
        if (!op) return NULL;
        Expr *node = copy_if_changed(ctx, e, op != e->unary_prefix.operand);
        node->unary_prefix.operand = op;
        Expr *v = try_eval_const(ctx, node);
        return v ? v : node;
    }
    case EXPR_BINARY: {
        Expr *l = const_fold_expr(ctx, e->binary.left);
        Expr *r = const_fold_expr(ctx, e->binary.right);
        if (!l || !r) return NULL;
        Expr *node = copy_if_changed(ctx, e, l != e->binary.left || r != e->binary.right);
        node->binary.left = l;
        node->binary.right = r;
        Expr *v = try_eval_const(ctx, node);
        return v ? v : node;
    }
    case EXPR_CAST: {
        Expr *op = const_fold_expr(ctx, e->cast.operand);
        if (!op) return NULL;
        Expr *node = copy_if_changed(ctx, e, op != e->cast.operand);
        node->cast.operand = op;
        Expr *w = retype_const_wrapper(ctx, op, e->cast.target);
        if (w) return w;
        Expr *v = try_eval_const(ctx, node);
        return v ? v : node;
    }
    case EXPR_FIELD:
        if (e->field.is_type_property) {
            Expr *v = const_fold_type_property(ctx, e);
            return v ? v : e;  /* a literal if host-foldable, else the macro node */
        }
        if (e->field.is_extern_const || e->field.is_variant_constructor ||
            e->field.object->kind == EXPR_TYPE_VAR_REF || fn_static_target(e))
            return e;
        /* A declared error constant (group.member) folds to its assigned code;
         * pass1 already patched the member's literal, so a copy is enough. */
        {
            const Expr *errlit = error_const_literal(e);
            if (errlit) {
                Expr *n = arena_alloc(ctx->arena, sizeof(Expr));
                *n = *errlit;
                n->loc = e->loc;
                return n;
            }
        }
        /* Dotted module-const access (cfg.block_bits): check_module_member
         * resolved the member symbol, so fold it as a bare ident reference. */
        if (e->field.resolved_member && e->field.resolved_member->kind == DECL_LET) {
            Expr *ref = arena_alloc(ctx->arena, sizeof(Expr));
            ref->kind = EXPR_IDENT;
            ref->loc = e->loc;
            ref->ident.name = e->field.name;
            ref->ident.resolved_sym = e->field.resolved_member;
            return const_fold_expr(ctx, ref);
        }
        return NULL;
    case EXPR_STRUCT_LIT: {
        int fc = e->struct_lit.field_count;
        FieldInit *fields = NULL;   /* copied on the first changed value */
        for (int i = 0; i < fc; i++) {
            Expr *v = const_fold_expr(ctx, e->struct_lit.fields[i].value);
            if (!v) return NULL;
            if (!const_fixed_array_init_ok(e, &e->struct_lit.fields[i], v)) return NULL;
            if (v != e->struct_lit.fields[i].value && !fields)
                fields = arena_dup(ctx->arena, e->struct_lit.fields, fc, sizeof *fields);
            if (fields) fields[i].value = v;
        }
        Expr *n = copy_if_changed(ctx, e, fields != NULL);
        if (fields) n->struct_lit.fields = fields;
        return n;
    }
    case EXPR_TUPLE_LIT: {
        bool failed = false;
        Expr **elems = fold_list(ctx, e->tuple_lit.elems, e->tuple_lit.elem_count, &failed);
        if (failed) return NULL;
        Expr *n = copy_if_changed(ctx, e, elems != e->tuple_lit.elems);
        n->tuple_lit.elems = elems;
        return n;
    }
    case EXPR_ARRAY_LIT: {
        bool failed = false;
        Expr **elems = fold_list(ctx, e->array_lit.elems, e->array_lit.elem_count, &failed);
        if (failed) return NULL;
        Expr *size = e->array_lit.size_expr
            ? const_fold_expr(ctx, e->array_lit.size_expr)
            : NULL;
        if (e->array_lit.size_expr && !size) return NULL;
        if (elems == e->array_lit.elems && size == e->array_lit.size_expr) return e;
        Expr *n = copy_if_changed(ctx, e, true);
        n->array_lit.codegen_backing_name = NULL;
        n->array_lit.elems = elems;
        n->array_lit.size_expr = size;
        return n;
    }
    case EXPR_SLICE_LIT: {
        Expr *p = const_fold_expr(ctx, e->slice_lit.ptr_expr);
        Expr *l = const_fold_expr(ctx, e->slice_lit.len_expr);
        if (!p || !l) return NULL;
        /* Const-context slice literals are emitted as C file-scope initializers
         * with no runtime guard, so a bad len must be caught here. A literal
         * len (length_literal_value) was already judged in check_expr, so
         * report only another constant len (`0 - 1`, a reference to a negative
         * const) whose folded value is out of range. */
        int64_t lit_len;
        if (!length_literal_value(e->slice_lit.len_expr, &lit_len)) {
            /* A len is at most a u32 (only those widen to i64), so an
             * unsigned value fits int64_t. */
            ConstScalar cs;
            char *msg = const_read_scalar(l, &cs)
                ? static_length_error("slice literal length", (int64_t)cs.val, false) : NULL;
            if (msg) {
                diag_error(e->slice_lit.len_expr->loc, "%s", msg);
                free(msg);
            }
        }
        Expr *n = copy_if_changed(ctx, e, p != e->slice_lit.ptr_expr ||
                                          l != e->slice_lit.len_expr);
        n->slice_lit.ptr_expr = p;
        n->slice_lit.len_expr = l;
        return n;
    }
    case EXPR_SOME: {
        Expr *v = const_fold_expr(ctx, e->some_expr.value);
        if (!v) return NULL;
        /* A null-sentinel some(p) compiles to a runtime null-guard
         * (statement-expression), which is not a valid C file-scope constant
         * initializer. A provably-non-null payload emits the bare pointer, a
         * valid constant; reject anything else here (a provably-null payload
         * was already rejected by check_expr). */
        if (e->type && e->type->kind == TYPE_OPTION &&
            option_inner_is_null_sentinel(e->type->option.inner) &&
            !ptr_value_provably_nonnull(v)) {
            diag_error(e->loc,
                "some() of a possibly-null pointer is not allowed in a constant "
                "initializer; wrap a provably non-null pointer or initialize at "
                "runtime");
            return NULL;
        }
        Expr *n = copy_if_changed(ctx, e, v != e->some_expr.value);
        n->some_expr.value = v;
        return n;
    }
    case EXPR_OK: {
        if (!e->ok_expr.value) return e;   /* bare `ok`, a void! */
        Expr *v = const_fold_expr(ctx, e->ok_expr.value);
        if (!v) return NULL;
        Expr *n = copy_if_changed(ctx, e, v != e->ok_expr.value);
        n->ok_expr.value = v;
        return n;
    }
    case EXPR_ERR: {
        Expr *c = const_fold_expr(ctx, e->err_expr.code);
        if (!c) return NULL;
        /* A not-provably-nonzero code compiles to a runtime zero-guard
         * (statement-expression), which is not a valid C file-scope constant
         * initializer. Codegen omits the guard in const context, so reject
         * anything not provably non-zero here, as for some() above (a
         * provably-zero code was already rejected by check_expr). */
        if (!int_value_provably_nonzero(c)) {
            diag_error(e->loc,
                "err() with a possibly-zero code is not allowed in a constant "
                "initializer; use a non-zero literal or initialize at runtime");
            return NULL;
        }
        Expr *n = copy_if_changed(ctx, e, c != e->err_expr.code);
        n->err_expr.code = c;
        return n;
    }
    case EXPR_CALL: {
        if (e->call.func->kind != EXPR_FIELD ||
            !e->call.func->field.is_variant_constructor)
            return NULL;
        bool failed = false;
        Expr **args = fold_list(ctx, e->call.args, e->call.arg_count, &failed);
        if (failed) return NULL;
        Expr *n = copy_if_changed(ctx, e, args != e->call.args);
        n->call.args = args;
        return n;
    }
    default:
        return NULL;
    }
}

/* What the initializer of a `let` outside a function (decl_is_static) may
 * contain once folded: what is emitted as a C constant expression. It may not
 * call a function (other than constructing a union variant), read a variable,
 * allocate or run a check. Called after type checking, so e->type is set. */
static bool is_const_expr(Expr *e) {
    if (!e) return true;
    switch (e->kind) {
    case EXPR_INT_LIT:
    case EXPR_FLOAT_LIT:
    case EXPR_BOOL_LIT:
    case EXPR_CHAR_LIT:
    case EXPR_STRING_LIT:
    case EXPR_CSTRING_LIT:
    case EXPR_VOID_LIT:
    case EXPR_SIZE_OF:
    case EXPR_ALIGN_OF:
    case EXPR_DEFAULT:
        return true;
    case EXPR_IDENT:
        /* A static function's name is its code, a constant; any other name
         * reads a variable. */
        return fn_static_target(e) != NULL;
    case EXPR_TYPE_VAR_REF:
        return e->type_var_ref.is_const_param;
    case EXPR_FN_INST:
        return true;
    case EXPR_FUNC:
        return e->func.capture_count == 0;
    case EXPR_UNARY_PREFIX:
        /* Negation, boolean not and bitwise not, and the address of a
         * constant; deref (*) and any other address-of read storage. */
        if (const_address(e, NULL, NULL)) return true;
        if (e->unary_prefix.op == TOK_AMP && fn_static_target(e->unary_prefix.operand))
            return true;
        if (e->unary_prefix.op != TOK_MINUS && e->unary_prefix.op != TOK_BANG &&
            e->unary_prefix.op != TOK_TILDE)
            return false;
        return is_const_expr(e->unary_prefix.operand);
    case EXPR_BINARY:
        switch (e->binary.op) {
        case TOK_SLASH: case TOK_PERCENT:
            /* integer div/mod emits a zero check, not a C constant */
            if (e->type && type_is_integer(e->type)) return false;
            break;
        case TOK_EQEQ: case TOK_BANGEQ:
            /* aggregate equality calls a generated comparison function */
            if (e->binary.left->type && type_needs_eq_func(e->binary.left->type))
                return false;
            break;
        case TOK_LT: case TOK_GT: case TOK_LTEQ: case TOK_GTEQ: case TOK_COMPARE:
            /* so does their order, and compare always */
            if (e->binary.op == TOK_COMPARE ||
                (e->binary.left->type && type_needs_cmp_func(e->binary.left->type)))
                return false;
            break;
        default:
            break;
        }
        return is_const_expr(e->binary.left) && is_const_expr(e->binary.right);
    case EXPR_CAST:
        /* cstr-to-str measures its string at run time */
        if (e->cast.operand->type &&
            is_cstr_type(e->cast.operand->type) && is_str_type(e->cast.target))
            return false;
        return is_const_expr(e->cast.operand);
    case EXPR_FIELD:
        /* Extern constants (C macros/enums), union and enum variants, static
         * type properties (i32.min, f64.nan, ...) and declared error codes. */
        return e->field.is_extern_const || e->field.is_variant_constructor ||
               e->field.is_type_property || error_const_literal(e) != NULL ||
               e->field.object->kind == EXPR_TYPE_VAR_REF ||    /* 'a.max */
               fn_static_target(e) != NULL;
    case EXPR_STRUCT_LIT:
        for (int i = 0; i < e->struct_lit.field_count; i++)
            if (!is_const_expr(e->struct_lit.fields[i].value)) return false;
        return true;
    case EXPR_TUPLE_LIT:
        for (int i = 0; i < e->tuple_lit.elem_count; i++)
            if (!is_const_expr(e->tuple_lit.elems[i])) return false;
        return true;
    case EXPR_ARRAY_LIT:
        /* A module constant's backing array is lifted to file scope. */
        for (int i = 0; i < e->array_lit.elem_count; i++)
            if (!is_const_expr(e->array_lit.elems[i])) return false;
        return is_const_expr(e->array_lit.size_expr);
    case EXPR_SLICE_LIT:
        /* A slice over an address the program supplies
         * (`u8[] { ptr = (u8*) 0xA0000usize, len = ... }`) is not storage the
         * compiler owns, so it must stay writable. */
        return is_const_expr(e->slice_lit.ptr_expr) &&
               is_const_expr(e->slice_lit.len_expr);
    case EXPR_SOME:
        return is_const_expr(e->some_expr.value);
    case EXPR_OK:
        return is_const_expr(e->ok_expr.value);
    case EXPR_ERR:
        /* A possibly-zero err code is rejected separately by const_fold_expr. */
        return is_const_expr(e->err_expr.code);
    case EXPR_CALL:
        if (e->call.func->kind != EXPR_FIELD || !e->call.func->field.is_variant_constructor)
            return false;
        for (int i = 0; i < e->call.arg_count; i++)
            if (!is_const_expr(e->call.args[i])) return false;
        return true;
    default:
        return false;
    }
}

/* The type variables a declaration binds: those of its function's parameters
 * and its <>; none for any other value. */
typedef struct { const char **vars; int count, cap; } BoundVars;

/* Report a type variable in the written type `*t` that `b` lacks, and make the
 * type an error. */
static void reject_unbound_var(Type **t, const BoundVars *b, SrcLoc loc) {
    if (!*t) return;
    const char **vars = NULL;
    int n = 0, cap = 0;
    type_collect_vars(*t, &vars, &n, &cap);
    for (int i = 0; i < n; i++) {
        bool bound = false;
        for (int k = 0; k < b->count; k++) bound = bound || b->vars[k] == vars[i];
        if (bound) continue;
        diag_error(loc, "type variable %s is not bound by an enclosing generic function: a "
            "function's type variables are those in its parameters' types and its <>", vars[i]);
        *t = type_error();
        break;
    }
    free(vars);
}

/* The same for every type written in `e`. A lambda's parameters are left to
 * check_func, which says that a lambda cannot introduce any. */
static void reject_unbound_vars(Expr *e, void *bound) {
    const BoundVars *b = bound;
    Type **t = NULL, **args = NULL;
    int n = 0;
    switch (e->kind) {
    case EXPR_CALL:      args = e->call.type_args; n = e->call.type_arg_count; break;
    case EXPR_FIELD:     args = e->field.type_args; n = e->field.type_arg_count; break;
    case EXPR_CAST:      t = &e->cast.target; break;
    case EXPR_BIT_CAST:  t = &e->bit_cast_expr.target; break;
    case EXPR_ENUM_OF:   t = &e->enum_of_expr.target; break;
    case EXPR_SIZE_OF:   t = &e->size_of_expr.target; break;
    case EXPR_ALIGN_OF:  t = &e->align_of_expr.target; break;
    case EXPR_DEFAULT:   t = &e->default_expr.target; break;
    case EXPR_ERR:       t = &e->err_expr.target; break;
    case EXPR_ALLOC:     t = &e->alloc_expr.alloc_type; break;
    case EXPR_ARRAY_LIT: t = &e->array_lit.elem_type; break;
    case EXPR_SLICE_LIT: t = &e->slice_lit.elem_type; break;
    default: break;
    }
    if (t) reject_unbound_var(t, b, e->loc);
    for (int i = 0; i < n; i++) reject_unbound_var(&args[i], b, e->loc);
    expr_for_each_written_child(e, reject_unbound_vars, bound);
}

/* ---- Recursive return types: inference ----
 * (See "Recursive return types" above for the rule.) */

static void report_unknown(CheckCtx *ctx, SrcLoc loc, const char *names, bool one,
                           bool explained) {
    UnknownResults *u = arena_alloc(ctx->arena, sizeof *u);
    *u = (UnknownResults){ ctx->unknown_results, loc, names, one, explained };
    ctx->unknown_results = u;
}

/* The functions whose results could not be typed. When some other error kept
 * inference from typing one, that error is report enough. */
static void report_unknown_results(CheckCtx *ctx) {
    bool any = diag_error_count() > 0;
    for (UnknownResults *u = ctx->unknown_results; u; u = u->next) {
        if (u->explained && any) continue;
        if (u->one)
            diag_error(u->loc, "cannot tell what '%s' returns: the type of every result depends "
                "on what '%s' itself returns, so there is none to start from",
                u->names, u->names);
        else
            diag_error(u->loc, "cannot tell what %s return: they call each other, and the type "
                "of every result depends on what one of them returns, so there is none to "
                "start from", u->names);
    }
}

/* Check a copy of the lambda or value `init` and return its type, or for a
 * function its return type, which may be unknown. `sym` is the declaration's
 * symbol; a local function passes its hand-off in ctx->pending instead.
 * *explained is set when an error the real check will report was met. */
static Type *infer_once(CheckCtx *ctx, Symbol *sym, Expr *init, bool *explained) {
    LetToFunc saved_handoff = ctx->pending;
    bool saved_top = ctx->is_top_level_init, saved_static = ctx->in_static_init;
    bool fn = init->kind == EXPR_FUNC && (!sym || decl_is_function(sym->decl));
    if (sym) {
        ctx->is_top_level_init = fn;
        ctx->pending.fn_sym = fn ? sym : NULL;
        ctx->in_static_init = !fn && decl_is_static(sym->decl);
    }
    Expr *copy = expr_clone(ctx->arena, init);
    int errors = diag_muted_count();
    Type *t = fn ? check_func(ctx, copy) : check_expr(ctx, copy);
    *explained = diag_muted_count() > errors || (fn && always_self_recurses(sym, copy));
    ctx->pending = saved_handoff;
    ctx->is_top_level_init = saved_top;
    ctx->in_static_init = saved_static;
    return fn && t->kind == TYPE_FUNC ? t->func.return_type : t;
}

/* Find the return type of the local function `fn`, whose hand-off to its lambda
 * is in ctx->pending and whose return type is `cell`. */
static void infer_local(CheckCtx *ctx, Expr *fn, const char *name, Type *cell) {
    bool was = set_inferring(ctx, true);
    int mark = diag_muted_count();
    bool explained;
    Type *t = infer_once(ctx, NULL, fn, &explained);
    diag_forget_muted(mark);
    set_inferring(ctx, was);
    if (!type_is_unknown(t)) {
        *cell = *t;
    } else if (was) {
        /* What is unknown may depend on the function being inferred around this. */
    } else if (t->kind == TYPE_UNRESOLVED && !explained) {
        *cell = *type_void();       /* see infer_group */
    } else {
        *cell = *type_error();
        report_unknown(ctx, fn->loc, name, true, explained);
    }
}

/* Find the types of the members of recursive group `g`, and leave each in its
 * declaration's `inferred`.
 *
 * When some are left unknown, those functions never return without calling one
 * another. If each of their results is such a call handed on, no value is wanted
 * anywhere, and they are void: two functions that loop by calling each other in
 * turn are a program. Any other use of an unknown result is an error. */
static void infer_group(CheckCtx *ctx, RecGroup *g) {
    if (!g || g->inferred) return;
    g->inferred = true;
    int n = g->count;
    /* Where each member's unknown type goes: a function's return type, and any
       other member's whole type. */
    Type **cells = arena_alloc(ctx->arena, sizeof(Type *) * (size_t)n);
    bool *known = arena_alloc(ctx->arena, sizeof(bool) * (size_t)n);
    bool *explained = arena_alloc(ctx->arena, sizeof(bool) * (size_t)n);
    bool *pure = arena_alloc(ctx->arena, sizeof(bool) * (size_t)n);
    bool was = set_inferring(ctx, false);       /* the parameter types are checked for real */
    for (int i = 0; i < n; i++) {
        Symbol *m = g->members[i];
        known[i] = m->type != NULL;             /* already checked, for a type's sake */
        if (known[i]) continue;
        SavedCtxScope saved;
        enter_decl_scope(ctx, m, &saved);
        if (decl_is_function(m->decl)) {
            m->type = recursive_fn_type(ctx, m->decl->let.init, &cells[i]);
        } else {
            m->type = cells[i] = arena_alloc(ctx->arena, sizeof(Type));
            cells[i]->kind = TYPE_UNRESOLVED;
        }
        restore_scope(ctx, &saved);
        m->decl->let.inferred = m->type;
    }
    set_inferring(ctx, true);
    int mark = diag_muted_count();
    for (bool progress = true; progress; ) {
        progress = false;
        for (int i = 0; i < n; i++) {
            if (known[i]) continue;
            Symbol *m = g->members[i];
            SavedLetScope saved;
            enter_let_scope(ctx, m, &saved);
            Type *t = infer_once(ctx, m, m->decl->let.init, &explained[i]);
            leave_let_scope(ctx, &saved);
            pure[i] = t->kind == TYPE_UNRESOLVED;
            if (type_is_unknown(t)) continue;
            *cells[i] = *t;
            known[i] = progress = true;
        }
    }
    diag_forget_muted(mark);
    set_inferring(ctx, was);

    bool all_pure = true, any_explained = false;
    int unknown = 0;
    for (int i = 0; i < n; i++) {
        if (known[i]) continue;
        if (!decl_is_function(g->members[i]->decl)) {
            any_explained = true;               /* a constant defined by itself */
            continue;
        }
        unknown++;
        all_pure = all_pure && pure[i];
        any_explained = any_explained || explained[i];
    }
    SrcLoc loc = {0};
    const char *names = NULL;
    int listed = 0;
    for (int i = 0; i < n; i++) {
        if (g->members[i]->decl->let.inferred) g->members[i]->type = NULL;
        if (known[i]) continue;
        *cells[i] = all_pure && !any_explained ? *type_void() : *type_error();
        if (!decl_is_function(g->members[i]->decl)) continue;
        const char *name = g->members[i]->decl->let.name;
        if (listed++ == 0) {
            loc = g->members[i]->decl->loc;
            names = unknown == 1 ? name : arena_sprintf(ctx->arena, "'%s'", name);
        } else {
            names = arena_sprintf(ctx->arena, "%s%s'%s'", names,
                                  listed == unknown ? " and " : ", ", name);
        }
    }
    if (unknown && (!all_pure || any_explained))
        report_unknown(ctx, loc, names, unknown == 1, any_explained);
}

static void check_decl_let(CheckCtx *ctx, Decl *d) {
    BoundVars bound = {0};
    if (decl_is_function(d)) {
        const Expr *fn = d->let.init;
        for (int i = 0; i < fn->func.param_count; i++)
            type_collect_vars(fn->func.params[i].type, &bound.vars, &bound.count, &bound.cap);
        for (int i = 0; i < fn->func.explicit_type_var_count; i++)
            DA_APPEND(bound.vars, bound.count, bound.cap, fn->func.explicit_type_vars[i]);
    }
    if (d->let.init) reject_unbound_vars(d->let.init, &bound);
    free(bound.vars);

    /* For function declarations, pre-register a partial function type
     * so the body can make recursive calls. A `let mut` bound to a lambda is
     * a variable, whose initializer is an ordinary lambda: as for a local
     * `let mut`, it cannot refer to the variable itself. */
    const char *lookup_name = d->let.name;
    Symbol *sym = resolve_symbol(ctx, lookup_name);
    if (sym && !sym->type) infer_group(ctx, d->let.rec_group);

    Type *recursive_ret = NULL;
    if (decl_is_function(d) && sym && !sym->type) {
        sym->type = d->let.inferred;
        if (sym->type) recursive_ret = sym->type->func.return_type;
        else sym->type = recursive_fn_type(ctx, d->let.init, &recursive_ret);
    }

    bool saved_top = ctx->is_top_level_init;
    LetToFunc saved_handoff = ctx->pending;
    if (decl_is_function(d)) {
        ctx->is_top_level_init = true;
        ctx->pending.fn_sym = sym;   /* kind context for const params in the body */
    }

    /* A session binding that is not a function is not in scope in its own
     * initializer, as a local `let` is not: `let x = x + 1` at the prompt
     * reads the x entered before it. Its symbol has no name until then. */
    const char *unbound = NULL;
    if (d->let.is_session && !decl_is_function(d) && sym && sym->decl == d) {
        unbound = sym->name;
        sym->name = NULL;
    }

    bool saved_static = ctx->in_static_init;
    ctx->in_static_init = decl_is_static(d) && !decl_is_function(d);
    Type *t = check_let_init(ctx, d->let.init);
    d->let.is_checked = true;
    ctx->in_static_init = saved_static;
    if (unbound) sym->name = unbound;
    ctx->pending = saved_handoff;
    ctx->is_top_level_init = saved_top;
    bool binds_nothing = d->let.is_session_stmt &&
                         (t->kind == TYPE_VOID || t->kind == TYPE_NEVER);
    if (!type_is_error(t) && !binds_nothing && !bindable_type(t, d->loc, d->let.name))
        t = type_error();

    /* If we pre-registered a recursive function type, patch the return type */
    if (recursive_ret) settle_recursive_ret(t, recursive_ret);

    d->let.resolved_type = decl_is_function(d) && d->let.init->func.is_seq ? d->let.init->type : t;
    if (sym) sym->type = t;
    /* An immutable binding to a static function stands for that function. */
    if (!d->let.is_mut && !decl_is_function(d) && d->let.init && t->kind == TYPE_FUNC)
        d->let.static_fn = (Expr *)static_fn_of(ctx, d->let.init);
    /* Add to scope so later decls can reference it */
    const char *cg_name = d->let.codegen_name ? d->let.codegen_name : d->let.name;
    /* Global binding: go-to-def resolves via the Symbol, so the def_loc is unused
     * here, but pass the decl loc for consistency. */
    scope_add(ctx->scope, d->let.name, cg_name, t, d->let.is_mut, d->loc);
}

/* Fold every fixed-array size expression in a field type, wherever it sits:
 * under pointers, options, results and slices, in function types, in nested
 * struct and union fields, and in stub type arguments: named consts resolve
 * in the decl's own scope, concrete sizes fold to a positive `size`, and
 * const-param sizes keep a normalized symbolic form for per-instance folding.
 * A stub's constant arguments fold the same way. Stub names are left to
 * canonicalize_field_stubs, which pass 0 runs next. */
static void normalize_type_sizes(CheckCtx *ctx, Type *t) {
    if (!t) return;
    switch (t->kind) {
    case TYPE_POINTER: normalize_type_sizes(ctx, t->pointer.pointee); return;
    case TYPE_OPTION:  normalize_type_sizes(ctx, t->option.inner); return;
    case TYPE_RESULT:  normalize_type_sizes(ctx, t->result.inner); return;
    case TYPE_SLICE:   normalize_type_sizes(ctx, t->slice.elem); return;
    case TYPE_FIXED_ARRAY:
        normalize_type_sizes(ctx, t->fixed_array.elem);
        resolve_size_ref_inplace(ctx, t, ctx->type_loc);
        return;
    case TYPE_STRUCT:
        for (int i = 0; i < t->struc.field_count; i++)
            normalize_type_sizes(ctx, t->struc.fields[i].type);
        return;
    case TYPE_UNION:
        for (int i = 0; i < t->unio.variant_count; i++)
            normalize_type_sizes(ctx, t->unio.variants[i].payload);
        return;
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            normalize_type_sizes(ctx, t->func.param_types[i]);
        normalize_type_sizes(ctx, t->func.return_type);
        return;
    case TYPE_STUB: {
        /* A constant argument, written as an expression or as a named
         * constant (`cbox<cfg.k * 2>`, `cbox<cfg.k>`), folds here as a size
         * does, so the field names its instance by the value. Only a constant
         * or an error is written back: a type stays a stub. */
        Symbol *sym = t->stub.name ? resolve_type_symbol(ctx, t->stub.name) : NULL;
        const uint8_t *kinds = sym && sym->is_generic &&
                               sym->type_param_count == t->stub.type_arg_count
                             ? sym->param_kinds : NULL;
        for (int i = 0; i < t->stub.type_arg_count; i++) {
            Type *a = t->stub.type_args[i];
            bool named_const = kinds && kinds[i] == GP_CONST && a &&
                               a->kind == TYPE_STUB && a->stub.type_arg_count == 0;
            if (named_const || (a && a->kind == TYPE_CONST_EXPR)) {
                Type *r = resolve_generic_arg(ctx, a, GP_CONST, ctx->type_loc);
                if (type_is_const_arg(r) || type_is_error(r)) t->stub.type_args[i] = r;
            } else {
                normalize_type_sizes(ctx, a);
            }
        }
        return;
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
        return;
    }
}

/* Fold a type decl's fixed-array size expressions and canonicalize its
 * struct and union field types. This runs as its own pass before any body
 * checking: instantiation (resolve_type, type_substitute) reads a template's
 * field types, so they must already name the declarations they mean
 * (including imported ones) and their size expressions must be folded when
 * the first body names the template, and that body may be in a module
 * checked before the template's own. */
static void canonicalize_type_decl(CheckCtx *ctx, Decl *d) {
    for_each_member_type(ctx, d, normalize_type_sizes);
    canonicalize_decl_field_stubs(ctx, d);
}

/* A fixed array that lies in a packed struct is read through a slice view
 * whose pointer is the array's address, which may be unaligned: only
 * elements that sit at any address are allowed. That covers the struct's own
 * fixed-array fields and those of the (unpacked) structs it holds by value.
 * (A packed struct held by value is checked at its own declaration.) */
static void check_packed_arrays(CheckCtx *ctx, Type *t, const char *field,
                                const char *packed, SrcLoc loc, int depth) {
    if (!t || type_is_error(t) || depth > 64) return;
    if (t->kind == TYPE_STUB && t->stub.name) {
        Symbol *s = resolve_type_symbol(ctx, t->stub.name);
        t = s ? s->type : NULL;
        if (!t) return;
    }
    if (t->kind == TYPE_FIXED_ARRAY) {
        if (!type_align_one(ctx, t->fixed_array.elem)) {
            diag_error(loc, "fixed array in field '%s' of packed struct '%s' must have "
                "elements of alignment 1 (u8, i8, bool, a packed struct, ...): its slice "
                "view's %s* may be unaligned", field, packed, type_name(t->fixed_array.elem));
            return;
        }
        check_packed_arrays(ctx, t->fixed_array.elem, field, packed, loc, depth + 1);
        return;
    }
    if (t->kind == TYPE_STRUCT && !t->struc.is_packed && !t->struc.bits_repr)
        for (int i = 0; i < t->struc.field_count; i++)
            check_packed_arrays(ctx, t->struc.fields[i].type, field, packed, loc, depth + 1);
}

/* Why C has nothing of type `t`, and what an extern declares instead; NULL
 * when C has it. The two backends disagree about such a type (the C compiler
 * rejects the emitted call, the native backend passes something C may not
 * expect), so no extern may name one. A pointer is C's whatever it points at.
 * A C function pointer's own signature is judged where the type is written
 * (check_c_func_type). */
static const char *type_not_in_c(CheckCtx *ctx, Type *t) {
    if (t && t->kind == TYPE_STUB && t->stub.name) {
        Symbol *s = resolve_type_symbol(ctx, t->stub.name);
        t = s ? s->type : NULL;
    }
    if (!t) return NULL;
    switch (t->kind) {
    case TYPE_SLICE:
        return is_str_type(t)
            ? "C has no str; declare the cstr or const cstr C has there"
            : "C has no slices; declare the pointer C has there, with the length "
              "passed as C passes it";
    case TYPE_OPTION:
        if (option_inner_is_null_sentinel(t->option.inner)) return NULL;
        if (t->option.inner && t->option.inner->kind == TYPE_FUNC)
            return type_not_in_c(ctx, t->option.inner);
        return "the only option C has is a pointer that may be NULL; declare the "
               "type C has there";
    case TYPE_FUNC:
        return "an FC function value carries a context, which C has no place for; "
               "write C's function pointer, extern (A) -> R";
    case TYPE_RESULT:
        return "C has no result types; declare the type C has there";
    case TYPE_UNION:
        return "C has no tagged unions; declare the type C has there, such as an "
               "extern union or struct";
    case TYPE_STRUCT:
        /* A struct C knows is an extern one (c_name), or an integer with named
         * bits. One declared in FC is a distinct type to C, even from a header's
         * struct with the same fields. */
        if (t->struc.c_name || t->struc.bits_repr) return NULL;
        return t->struc.is_tuple
            ? "C has no tuples; declare an extern struct"
            : "a struct declared in FC is not one of C's; declare C's with extern struct";
    case TYPE_FIXED_ARRAY:
        return type_not_in_c(ctx, t->fixed_array.elem);
    default:
        return NULL;
    }
}

/* Report each type in the signature of the extern function `name` that C does
 * not have. A result return is the error protocol's to judge (pass1), and so
 * is the type of an extern constant. */
static void check_extern_signature(CheckCtx *ctx, Type *ft, SrcLoc loc, const char *name) {
    const char *why;
    for (int i = 0; i < ft->func.param_count; i++) {
        Type *pt = ft->func.param_types[i];
        if ((why = type_not_in_c(ctx, pt)))
            diag_error(loc, "extern function '%s' parameter %d cannot have type '%s': %s",
                name, i + 1, type_name(pt), why);
    }
    Type *rt = ft->func.return_type;
    if (rt && rt->kind != TYPE_RESULT && (why = type_not_in_c(ctx, rt)))
        diag_error(loc, "extern function '%s' cannot return '%s': %s", name,
            type_name(rt), why);
}

/* Report each field of the extern struct or union `d` whose type C does not
 * have. */
static void check_extern_fields(CheckCtx *ctx, Decl *d) {
    for (int i = 0; i < d->struc.field_count; i++) {
        StructField *f = &d->struc.fields[i];
        const char *why = type_not_in_c(ctx, f->type);
        if (why)
            diag_error(f->loc, "extern %s field '%s' cannot have type '%s': %s",
                d->struc.is_c_union ? "union" : "struct", f->name, type_name(f->type), why);
    }
}

/* Resolve the types an extern's signature names, in the scope of its module,
 * as a parameter's type is, and check that C has them. One that names
 * something unknown or a type C lacks is poisoned, so that its uses don't
 * report it again. */
static void resolve_extern_type(CheckCtx *ctx, Decl *d) {
    Symbol *sym = ctx->module_symtab ? symtab_lookup_kind(ctx->module_symtab,
        d->ext.alias ? d->ext.alias : d->ext.name, DECL_EXTERN) : NULL;
    if (!sym || sym->decl != d) return;   /* misplaced or redefined: reported */
    SrcLoc saved = ctx->type_loc;
    ctx->type_loc = d->loc;
    int errs = diag_error_count();
    Type *t = resolve_type(ctx, d->ext.type);
    ctx->type_loc = saved;
    if (diag_error_count() == errs && t && t->kind == TYPE_FUNC)
        check_extern_signature(ctx, t, d->loc, d->ext.alias ? d->ext.alias : d->ext.name);
    d->ext.type = sym->type = diag_error_count() > errs ? type_error() : t;
}

/* Resolve an extern's type, and instantiate the generic types a struct's or
 * union's field types name. A pass of its own after canonicalize_type_decl: an
 * instance is built from its template's field types, which must be canonical by
 * then, and the template may be declared after the declaration that names it. */
static void instantiate_type_decl_fields(CheckCtx *ctx, Decl *d) {
    if (d->kind == DECL_EXTERN) {
        resolve_extern_type(ctx, d);
        return;
    }
    for_each_member_type(ctx, d, instantiate_field_type);
    if (d->kind == DECL_STRUCT && d->struc.is_extern) check_extern_fields(ctx, d);
    if (d->kind == DECL_STRUCT && d->struc.is_packed)
        for (int i = 0; i < d->struc.field_count; i++)
            check_packed_arrays(ctx, d->struc.fields[i].type, d->struc.fields[i].name,
                                mangled_source_name(d->struc.name), d->struc.fields[i].loc, 0);
}

/* Visit every struct, union and extern decl in a module, recursing into
 * submodules with the same scope handling as check_module_members. */
static void visit_module_type_decls(CheckCtx *ctx, Decl *mod_decl,
                                    SymbolTable *parent_members,
                                    void (*visit)(CheckCtx *, Decl *)) {
    for (int i = 0; i < mod_decl->module.decl_count; i++) {
        Decl *child = mod_decl->module.decls[i];
        if (child->kind == DECL_STRUCT || child->kind == DECL_UNION ||
            child->kind == DECL_EXTERN) {
            visit(ctx, child);
        } else if (child->kind == DECL_MODULE) {
            Symbol *sub_sym = symtab_lookup_kind(parent_members,
                child->module.name, DECL_MODULE);
            if (sub_sym && sub_sym->members) {
                SubmoduleFrame f;
                enter_submodule(ctx, sub_sym, &f);
                visit_module_type_decls(ctx, child, sub_sym->members, visit);
                restore_scope(ctx, &f.saved);
            }
        }
    }
}

/* Visit every struct, union and extern decl in the program, top-level and in
 * modules, each in the scope its file and module give it. */
static void visit_type_decls(CheckCtx *ctx, Program *prog, FileImportScopes *file_scopes,
                             void (*visit)(CheckCtx *, Decl *)) {
    const char *ns = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind == DECL_NAMESPACE) { ns = d->ns.name; continue; }

        /* File-level import scope for this decl's file */
        ImportTable *file_tbl = file_imports_find(file_scopes, d->loc.filename);
        ImportScope file_import_scope = { .table = file_tbl, .parent = NULL };

        if (d->kind == DECL_MODULE) {
            Symbol *mod_sym = symtab_lookup_module(ctx->symtab, d->module.name,
                d->module.ns_prefix ? d->module.ns_prefix : ns);
            if (!mod_sym || !mod_sym->members) continue;
            SavedCtxScope saved;
            enter_module_scope(ctx, mod_sym, &saved);
            visit_module_type_decls(ctx, d, mod_sym->members, visit);
            restore_scope(ctx, &saved);
        } else if (d->kind == DECL_STRUCT || d->kind == DECL_UNION ||
                   d->kind == DECL_EXTERN) {
            ctx->current_ns = ns;
            ctx->import_scope = file_tbl ? &file_import_scope : NULL;
            visit(ctx, d);
            ctx->import_scope = NULL;
        }
    }
    ctx->current_ns = NULL;
}

/* Type-check a `let` outside any function, and when it is a constant
 * (decl_is_static), fold its initializer, which must be a constant
 * expression: at the top level and in a module alike. */
static void check_static_let(CheckCtx *ctx, Decl *d) {
    check_decl_let(ctx, d);
    if (!decl_is_static(d)) return;
    /* Skip the const-expr gate if type-checking already errored (e.g.
     * type-level cycle, undefined name); otherwise fold would emit a second,
     * redundant diagnostic. */
    bool type_ok = d->let.resolved_type && d->let.resolved_type->kind != TYPE_ERROR;
    if (type_ok && d->let.init && d->let.init->kind != EXPR_FUNC &&
        d->let.const_fold_state != CONST_FOLD_DONE &&
        d->let.const_fold_state != CONST_FOLD_FAILED) {
        int errs_before = diag_error_count();
        if (!fold_static_let(ctx, d) && diag_error_count() == errs_before)
            diag_error(d->loc, "top-level initializer for '%s' must be a constant "
                "expression; code that must run belongs in a function, such as main",
                d->let.name);
    }
}

/* Recursively type-check module members, including arbitrarily nested submodules.
 * parent_members is the symbol table to look up submodule symbols in. */
static void check_module_members(CheckCtx *ctx, Decl *mod_decl,
                                 SymbolTable *parent_members) {
    for (int i = 0; i < mod_decl->module.decl_count; i++) {
        Decl *child = mod_decl->module.decls[i];
        if (child->kind == DECL_LET) {
            check_static_let(ctx, child);
        } else if (child->kind == DECL_MODULE) {
            Symbol *sub_sym = symtab_lookup_kind(parent_members,
                child->module.name, DECL_MODULE);
            if (sub_sym && sub_sym->members) {
                SubmoduleFrame f;
                enter_submodule(ctx, sub_sym, &f);
                ctx->scope = scope_new(ctx->arena, ctx->scope);
                ctx->scope->is_global = true;
                check_module_members(ctx, child, sub_sym->members);
                restore_scope(ctx, &f.saved);
            }
        }
    }
}

/* ---- Infinite-size (by-value recursive type) detection ----
 *
 * A struct or union that contains itself by value, directly or through a chain
 * of other by-value types, has no finite size and cannot be emitted as C; it
 * is a compile error. Build the by-value containment graph over all
 * (non-extern) struct/union declarations and report a cycle.
 *
 * Pointers and slices break the cycle (they are fixed-size indirections), so the
 * common `next: node*?` / `children: node[]` recursive patterns are fine. Fixed
 * arrays, options and results of a value type do propagate by-value
 * containment. */

/* Name of the struct/union declaration a type embeds by value
 * (type_byval_aggregate), or NULL. A generic instance names its template. */
static const char *byval_type_name(Type *t) {
    Type *a = type_byval_aggregate(t);
    if (!a) return NULL;
    if (a->kind == TYPE_STUB) return a->stub.name;
    return a->kind == TYPE_STRUCT ? a->struc.name : a->unio.name;
}

static void collect_aggregate_decls(Decl **decls, int count, Decl ***list, int *n, int *cap) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        if (d->kind == DECL_STRUCT) { if (!d->struc.is_extern) DA_APPEND(*list, *n, *cap, d); }
        else if (d->kind == DECL_UNION) DA_APPEND(*list, *n, *cap, d);
        else if (d->kind == DECL_MODULE) collect_aggregate_decls(d->module.decls, d->module.decl_count, list, n, cap);
    }
}

/* Resolve a by-value reference name to a unique UDT index. Returns -1 if the
 * name matches no UDT or more than one (ambiguous across modules/namespaces);
 * an ambiguous name is skipped so a valid program is never rejected. */
static int find_aggregate_decl(Decl **udts, int n, const char *name) {
    int found = -1;
    for (int i = 0; i < n; i++) {
        const char *un = udts[i]->kind == DECL_STRUCT ? udts[i]->struc.name : udts[i]->unio.name;
        if (un == name) { if (found >= 0) return -1; found = i; }
    }
    return found;
}

/* The name a message gives the struct or union emitted as `cname`: its
 * source name with its module path (`m.node`), as type_name shows the type.
 * Every declared type is in the global table under its C name too. */
static const char *aggregate_display_name(SymbolTable *symtab, const char *cname) {
    Symbol *sym = symtab_lookup(symtab, cname);
    Type *t = sym ? sym->type : NULL;
    const char *q = !t ? NULL
                  : t->kind == TYPE_STRUCT ? t->struc.qualified_name
                  : t->kind == TYPE_UNION  ? t->unio.qualified_name : NULL;
    return q ? q : mangled_source_name(cname);
}

/* DFS over by-value edges; on a back-edge to a node on the current stack, report
 * an infinite-size cycle. state: 0=unvisited, 1=on-stack, 2=done. */
static void visit_byval_containment(SymbolTable *symtab, Decl **udts, int n, int *state,
                                    int idx) {
    state[idx] = 1;
    Decl *d = udts[idx];
    if (d->kind == DECL_STRUCT) {
        for (int f = 0; f < d->struc.field_count; f++) {
            const char *tn = byval_type_name(d->struc.fields[f].type);
            if (!tn) continue;
            int j = find_aggregate_decl(udts, n, tn);
            if (j < 0) continue;
            if (state[j] == 1) {
                diag_error(d->loc, "type '%s' has infinite size: field '%s' contains "
                    "'%s' by value, forming a cycle; use a pointer or slice to break it",
                    aggregate_display_name(symtab, d->struc.name), d->struc.fields[f].name,
                    aggregate_display_name(symtab, tn));
            } else if (state[j] == 0) {
                visit_byval_containment(symtab, udts, n, state, j);
            }
        }
    } else { /* DECL_UNION */
        for (int v = 0; v < d->unio.variant_count; v++) {
            const char *tn = byval_type_name(d->unio.variants[v].payload);
            if (!tn) continue;
            int j = find_aggregate_decl(udts, n, tn);
            if (j < 0) continue;
            if (state[j] == 1) {
                diag_error(d->loc, "type '%s' has infinite size: variant '%s' contains "
                    "'%s' by value, forming a cycle; use a pointer or slice to break it",
                    aggregate_display_name(symtab, d->unio.name), d->unio.variants[v].name,
                    aggregate_display_name(symtab, tn));
            } else if (state[j] == 0) {
                visit_byval_containment(symtab, udts, n, state, j);
            }
        }
    }
    state[idx] = 2;
}

static void check_infinite_size(Program *prog, SymbolTable *symtab) {
    Decl **udts = NULL;
    int n = 0, cap = 0;
    collect_aggregate_decls(prog->decls, prog->decl_count, &udts, &n, &cap);
    if (n == 0) { free(udts); return; }
    int *state = xcalloc((size_t) n, sizeof(int));
    for (int i = 0; i < n; i++)
        if (state[i] == 0) visit_byval_containment(symtab, udts, n, state, i);
    free(state);
    free(udts);
}

/* ---- Private types in public declarations ----
 * Where a name can be used is bounded by the innermost `private` it is under,
 * its own or an enclosing module's: the module holding that declaration, or
 * its namespace at the top level. A declaration may not be usable where a type
 * in its signature or fields is not, since code there would get values of a
 * type it cannot name. Types are judged as inferred, so this runs after type
 * checking: `let open = () -> conn { ... }` mentions conn without writing it
 * as a type. */

/* The innermost private declaration `sym` is, or is inside; NULL when it can
 * be used anywhere. */
static const Symbol *innermost_private(const Symbol *sym) {
    while (sym && !sym->is_private) sym = sym->parent;
    return sym;
}

/* Does `sym` sit in the scope that the private declaration `priv` is limited
 * to? */
static bool inside_scope_of(const Symbol *sym, const Symbol *priv) {
    for (; sym->parent; sym = sym->parent)
        if (sym->parent == priv->parent) return true;
    return !priv->parent && sym->ns_prefix == priv->ns_prefix;
}

/* The first type named in `t` that cannot be used everywhere `user` can, with
 * the private declaration that limits it, or NULL. */
typedef struct { const Symbol *type, *priv; } HiddenType;

static bool find_hidden_type(SymbolTable *symtab, Type *t, const Symbol *user,
                             HiddenType *out);

static bool judge_type_symbol(const Symbol *type, const Symbol *user, HiddenType *out) {
    const Symbol *priv = innermost_private(type);
    /* A user outside that scope got the type from some other declaration,
     * which is the one reported. */
    if (!priv || !inside_scope_of(user, priv)) return false;
    const Symbol *user_priv = innermost_private(user);
    if (user_priv && inside_scope_of(user_priv, priv)) return false;
    *out = (HiddenType){ type, priv };
    return true;
}

static bool find_hidden_in(SymbolTable *symtab, Type **types, int count,
                           const Symbol *user, HiddenType *out) {
    for (int i = 0; i < count; i++)
        if (find_hidden_type(symtab, types[i], user, out)) return true;
    return false;
}

static bool find_hidden_type(SymbolTable *symtab, Type *t, const Symbol *user,
                             HiddenType *out) {
    diag_stack_check_here();
    if (!t) return false;
    switch (t->kind) {
    case TYPE_POINTER: return find_hidden_type(symtab, t->pointer.pointee, user, out);
    case TYPE_OPTION:  return find_hidden_type(symtab, t->option.inner, user, out);
    case TYPE_RESULT:  return find_hidden_type(symtab, t->result.inner, user, out);
    case TYPE_SLICE:   return find_hidden_type(symtab, t->slice.elem, user, out);
    case TYPE_FIXED_ARRAY:
        return find_hidden_type(symtab, t->fixed_array.elem, user, out);
    case TYPE_FUNC: case TYPE_C_FUNC:
        return find_hidden_in(symtab, t->func.param_types, t->func.param_count, user, out) ||
               find_hidden_type(symtab, t->func.return_type, user, out);
    case TYPE_STRUCT:
        if (t->struc.is_tuple) {
            for (int i = 0; i < t->struc.field_count; i++)
                if (find_hidden_type(symtab, t->struc.fields[i].type, user, out)) return true;
            return false;
        }
        return (t->struc.resolved_sym && judge_type_symbol(t->struc.resolved_sym, user, out)) ||
               find_hidden_in(symtab, t->struc.type_args, t->struc.type_arg_count, user, out);
    case TYPE_UNION:
        return (t->unio.resolved_sym && judge_type_symbol(t->unio.resolved_sym, user, out)) ||
               find_hidden_in(symtab, t->unio.type_args, t->unio.type_arg_count, user, out);
    case TYPE_ENUM:
        return t->enu.resolved_sym && judge_type_symbol(t->enu.resolved_sym, user, out);
    case TYPE_STUB: {
        /* A field type: a canonical name, which the global table has. */
        Symbol *s = symtab_lookup_type(symtab, t->stub.base_name ? t->stub.base_name
                                                                 : t->stub.name);
        const Type *named = s ? s->type : NULL;
        const Symbol *type = !named ? NULL
            : named->kind == TYPE_STRUCT ? named->struc.resolved_sym
            : named->kind == TYPE_UNION  ? named->unio.resolved_sym
            : named->kind == TYPE_ENUM   ? named->enu.resolved_sym : NULL;
        return (type && judge_type_symbol(type, user, out)) ||
               find_hidden_in(symtab, t->stub.type_args, t->stub.type_arg_count, user, out);
    }
    CASE_TYPE_PRIMITIVES:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        return false;
    }
    return false;
}

/* Judge one type of declaration `user`; `part` names the field or variant
 * that has it, NULL for the declaration's own type. */
static void check_exposed_type(SymbolTable *symtab, const Symbol *user, const char *part,
                               Type *t, SrcLoc loc) {
    HiddenType h;
    if (!find_hidden_type(symtab, t, user, &h)) return;
    char *what = part ? str_sprintf("'%s' of '%s'", part, user->name)
                      : str_sprintf("'%s'", user->name);
    char *scope = h.priv->parent ? str_sprintf("module '%s'", h.priv->parent->name) : NULL;
    if (!scope) {
        char *ns = ns_display_dup(h.priv->ns_prefix);
        scope = str_sprintf("namespace '%s::'", ns);
        free(ns);
    }
    diag_error(loc, "%s can be used outside %s, but its type uses '%s', which is "
        "private to it: make '%s' private, or '%s' public", what, scope,
        type_name(h.type->type), user->name, h.priv->name);
    free(what);
    free(scope);
}

static void check_exposed_types(SymbolTable *symtab, SymbolTable *decls) {
    for (int i = 0; i < decls->count; i++) {
        Symbol *s = &decls->symbols[i];
        Decl *d = s->decl;
        if (!d || symbol_is_mangled_type_twin(s)) continue;
        switch (s->kind) {
        case DECL_LET:
            check_exposed_type(symtab, s, NULL, d->let.resolved_type, d->loc);
            break;
        case DECL_EXTERN:
            check_exposed_type(symtab, s, NULL, s->type, d->loc);
            break;
        case DECL_STRUCT:
            for (int f = 0; f < d->struc.field_count; f++)
                check_exposed_type(symtab, s, d->struc.fields[f].name,
                                   d->struc.fields[f].type, d->struc.fields[f].loc);
            break;
        case DECL_UNION:
            for (int v = 0; v < d->unio.variant_count; v++)
                check_exposed_type(symtab, s, d->unio.variants[v].name,
                                   d->unio.variants[v].payload, d->unio.variants[v].loc);
            break;
        case DECL_MODULE:
            if (s->members) check_exposed_types(symtab, s->members);
            break;
        case DECL_ENUM:
        case DECL_IMPORT:
        case DECL_NAMESPACE:
        case DECL_ERROR:
            break;
        }
    }
}

/* ---- Module cycles ----
 * Top-level module A depends on top-level module B when anything written
 * inside A (at any depth, nested modules included) refers to something
 * declared inside B: an identifier that resolves there, a type named in an
 * annotation, field, payload, cast or literal, or an import. The dependency
 * graph must be acyclic. The check runs after type checking so each name is
 * judged by what it resolved to, never by its spelling: a binding that merely
 * shares a module's name is not a reference. Inferred types are not
 * scanned: a value reaches a module only through a written reference to
 * whatever produced it, so that dependency is already in the graph. */

typedef struct {
    Decl *decl;
    int module;     /* index of the top-level module containing decl */
} DeclOwner;

typedef struct {
    SymbolTable *symtab;
    Decl **mods;        /* top-level module declarations */
    int count;
    DeclOwner *owners;  /* every declaration inside a top-level module, sorted by address */
    int owner_count;
    int owner_cap;
    bool *deps;         /* deps[i * count + j]: module i depends on module j */
    SrcLoc *where;      /* where[i * count + j]: the first reference that made it so */
    int from;           /* the module whose declarations are being scanned */
    SrcLoc at;          /* location of the reference being scanned */
} ModuleGraph;

static int decl_owner_cmp(const void *a, const void *b) {
    uintptr_t x = (uintptr_t)((const DeclOwner *)a)->decl;
    uintptr_t y = (uintptr_t)((const DeclOwner *)b)->decl;
    return (x > y) - (x < y);
}

static void module_graph_own(ModuleGraph *g, Decl *d, int module) {
    DeclOwner o = { d, module };
    DA_APPEND(g->owners, g->owner_count, g->owner_cap, o);
    if (d->kind == DECL_MODULE)
        for (int i = 0; i < d->module.decl_count; i++)
            module_graph_own(g, d->module.decls[i], module);
}

static void module_graph_add(ModuleGraph *g, Symbol *target) {
    if (!target || !target->decl) return;
    DeclOwner key = { target->decl, 0 };
    DeclOwner *o = bsearch(&key, g->owners, (size_t)g->owner_count, sizeof key, decl_owner_cmp);
    if (!o || o->module == g->from) return;
    int edge = g->from * g->count + o->module;
    if (!g->deps[edge]) {
        g->deps[edge] = true;
        g->where[edge] = g->at;
    }
}

static void note_expr_refs(Expr *e, void *graph);

static void note_type_refs(ModuleGraph *g, Type *t) {
    if (!t) return;
    switch (t->kind) {
    case TYPE_POINTER:  note_type_refs(g, t->pointer.pointee); break;
    case TYPE_SLICE:    note_type_refs(g, t->slice.elem); break;
    case TYPE_OPTION:   note_type_refs(g, t->option.inner); break;
    case TYPE_RESULT:   note_type_refs(g, t->result.inner); break;
    case TYPE_FIXED_ARRAY:
        note_type_refs(g, t->fixed_array.elem);
        note_type_refs(g, t->fixed_array.size_ref);
        break;
    case TYPE_FUNC: case TYPE_C_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            note_type_refs(g, t->func.param_types[i]);
        note_type_refs(g, t->func.return_type);
        break;
    case TYPE_STRUCT:
        module_graph_add(g, t->struc.resolved_sym);
        for (int i = 0; i < t->struc.type_arg_count; i++)
            note_type_refs(g, t->struc.type_args[i]);
        if (t->struc.is_tuple)   /* a tuple's element types are written in place */
            for (int i = 0; i < t->struc.field_count; i++)
                note_type_refs(g, t->struc.fields[i].type);
        break;
    case TYPE_UNION:
        module_graph_add(g, t->unio.resolved_sym);
        for (int i = 0; i < t->unio.type_arg_count; i++)
            note_type_refs(g, t->unio.type_args[i]);
        break;
    case TYPE_ENUM:
        module_graph_add(g, t->enu.resolved_sym);
        break;
    case TYPE_STUB:
        /* A stub left in a declaration's field types carries its mangled
         * name, which the global table resolves unambiguously. */
        module_graph_add(g, symtab_lookup(g->symtab, t->stub.name));
        for (int i = 0; i < t->stub.type_arg_count; i++)
            note_type_refs(g, t->stub.type_args[i]);
        break;
    case TYPE_CONST_EXPR:
        note_expr_refs(t->const_expr.expr, g);
        break;
    CASE_TYPE_PRIMITIVES:
    case TYPE_ANY_PTR:
    case TYPE_TYPE_VAR:
    case TYPE_CONST_INT:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        break;
    }
}

static void note_type_args(ModuleGraph *g, Type **args, int count) {
    for (int i = 0; i < count; i++) note_type_refs(g, args[i]);
}

static void note_expr_refs(Expr *e, void *graph) {
    ModuleGraph *g = graph;
    g->at = e->loc;
    switch (e->kind) {
    case EXPR_IDENT:
        module_graph_add(g, e->ident.resolved_sym);
        module_graph_add(g, e->ident.companion_module);
        break;
    case EXPR_FN_INST:
        note_type_args(g, e->fn_inst.type_args, e->fn_inst.type_arg_count);
        break;
    case EXPR_STRUCT_LIT:
        module_graph_add(g, e->struct_lit.resolved_sym);
        break;
    case EXPR_CALL:
        note_type_args(g, e->call.type_args, e->call.type_arg_count);
        break;
    case EXPR_FIELD:
    case EXPR_DEREF_FIELD:
        note_type_args(g, e->field.type_args, e->field.type_arg_count);
        break;
    case EXPR_FUNC:
        for (int i = 0; i < e->func.param_count; i++) {
            g->at = e->func.params[i].loc;
            note_type_refs(g, e->func.params[i].type);
        }
        break;
    case EXPR_CAST:         note_type_refs(g, e->cast.target); break;
    case EXPR_BIT_CAST:      note_type_refs(g, e->bit_cast_expr.target); break;
    case EXPR_ENUM_OF:      note_type_refs(g, e->enum_of_expr.target); break;
    case EXPR_ERR:          note_type_refs(g, e->err_expr.target); break;
    case EXPR_SIZE_OF:       note_type_refs(g, e->size_of_expr.target); break;
    case EXPR_ALIGN_OF:      note_type_refs(g, e->align_of_expr.target); break;
    case EXPR_DEFAULT:      note_type_refs(g, e->default_expr.target); break;
    case EXPR_ALLOC:        note_type_refs(g, e->alloc_expr.alloc_type); break;
    case EXPR_ARRAY_LIT:    note_type_refs(g, e->array_lit.elem_type); break;
    case EXPR_SLICE_LIT:    note_type_refs(g, e->slice_lit.elem_type); break;
    default: break;
    }
    expr_for_each_written_child(e, note_expr_refs, graph);
}

static void note_static_assert_refs(ModuleGraph *g, StaticAssert *sa, int count) {
    for (int i = 0; i < count; i++)
        if (sa[i].cond) note_expr_refs(sa[i].cond, g);
}

static void note_decl_refs(ModuleGraph *g, Decl *d) {
    g->at = d->loc;
    switch (d->kind) {
    case DECL_LET: {
        Expr *init = d->let.written_init ? d->let.written_init : d->let.init;
        if (init) note_expr_refs(init, g);
        break;
    }
    case DECL_STRUCT:
        for (int i = 0; i < d->struc.field_count; i++) {
            if (d->struc.fields[i].loc.line) g->at = d->struc.fields[i].loc;
            note_type_refs(g, d->struc.fields[i].type);
        }
        note_static_assert_refs(g, d->struc.static_asserts, d->struc.static_assert_count);
        break;
    case DECL_UNION:
        for (int i = 0; i < d->unio.variant_count; i++) {
            if (d->unio.variants[i].loc.line) g->at = d->unio.variants[i].loc;
            note_type_refs(g, d->unio.variants[i].payload);
        }
        note_static_assert_refs(g, d->unio.static_asserts, d->unio.static_assert_count);
        break;
    case DECL_EXTERN:
        note_type_refs(g, d->ext.type);
        break;
    case DECL_IMPORT:
        module_graph_add(g, d->import.resolved_sym);
        module_graph_add(g, d->import.resolved_companion);
        module_graph_add(g, d->import.resolved_module);
        break;
    case DECL_MODULE:
        for (int i = 0; i < d->module.decl_count; i++)
            note_decl_refs(g, d->module.decls[i]);
        break;
    case DECL_ENUM:
    case DECL_NAMESPACE:
    case DECL_ERROR:
        break;
    }
}

/* Report the cycle closed by the edge u -> path[at], naming where each
 * module refers to the next. */
static void report_module_cycle(ModuleGraph *g, const int *path, int depth, int at, int u) {
    Decl *first = g->mods[path[at]];
    char *msg = str_appendf(NULL, "circular reference between modules '%s' and '%s':",
                            g->mods[u]->module.name, first->module.name);
    for (int i = at; i < depth; i++) {
        int a = path[i];
        int b = i + 1 < depth ? path[i + 1] : path[at];
        SrcLoc w = g->where[a * g->count + b];
        msg = str_appendf(msg, "%s '%s' refers to '%s' at %s:%d:%d",
                          i == at ? "" : (i + 1 == depth ? ", and" : ","),
                          g->mods[a]->module.name, g->mods[b]->module.name,
                          w.filename ? w.filename : "?", w.line, w.col);
    }
    diag_error(g->mods[u]->loc, "%s", msg);
    free(msg);
}

/* Depth-first search from u, reporting the first edge back onto the current
 * path. color: 0 unvisited, 1 on the path, 2 finished. path[0..depth) is the
 * current path, ending at u. */
static bool module_graph_find_cycle(ModuleGraph *g, int u, int *color, int *path, int depth) {
    color[u] = 1;
    path[depth++] = u;
    for (int v = 0; v < g->count; v++) {
        if (!g->deps[u * g->count + v]) continue;
        if (color[v] == 1) {
            int at = depth - 1;
            while (path[at] != v) at--;
            report_module_cycle(g, path, depth, at, u);
            return true;
        }
        if (color[v] == 0 && module_graph_find_cycle(g, v, color, path, depth)) return true;
    }
    color[u] = 2;
    return false;
}

static void check_module_cycles(SymbolTable *symtab) {
    int count = 0;
    for (int i = 0; i < symtab->count; i++)
        if (symtab->symbols[i].kind == DECL_MODULE) count++;
    if (count < 2) return;

    ModuleGraph g = {
        .symtab = symtab,
        .mods = xmalloc(sizeof(Decl *) * (size_t)count),
        .count = count,
        .deps = xcalloc((size_t)count * (size_t)count, sizeof(bool)),
        .where = xcalloc((size_t)count * (size_t)count, sizeof(SrcLoc)),
    };
    int n = 0;
    for (int i = 0; i < symtab->count; i++)
        if (symtab->symbols[i].kind == DECL_MODULE) g.mods[n++] = symtab->symbols[i].decl;
    for (int i = 0; i < count; i++)
        module_graph_own(&g, g.mods[i], i);
    qsort(g.owners, (size_t)g.owner_count, sizeof *g.owners, decl_owner_cmp);

    for (g.from = 0; g.from < count; g.from++)
        note_decl_refs(&g, g.mods[g.from]);

    int *color = xcalloc((size_t)count, sizeof(int));
    int *path = xmalloc(sizeof(int) * (size_t)count);
    for (int u = 0; u < count; u++)
        if (color[u] == 0 && module_graph_find_cycle(&g, u, color, path, 0)) break;
    free(path);
    free(color);
    free(g.owners);
    free(g.where);
    free(g.deps);
    free(g.mods);
}

/* ---- Recursive groups ----
 * Before any body is checked, find the lets that lead back to themselves: the
 * strongly connected components of the graph of which let names which, where a
 * function is among them. infer_group finds the types of a component's members
 * together. Constants are in the graph because a call can go through one, such
 * as a table of functions. The names are resolved syntactically, from each let's
 * own scope, without checking anything; a reference that resolves wrongly (say, a
 * local shadowing a function) can only make a group larger, which costs time and
 * changes no type. */

typedef struct {
    Symbol *sym;
    Decl **refs;          /* the lets its initializer names */
    int ref_count, ref_cap;
    int index, low;       /* Tarjan's; index -1 = unvisited */
    bool on_stack;
} FnNode;

/* Sentinel for "looked up, found nothing" in a resolution cache. */
#define RESOLVED_NONE ((intptr_t)-1)

typedef struct {
    CheckCtx *ctx;
    FnNode *nodes;
    int count, cap;
    PtrMap fn_names;      /* every let's (interned) name */
    uint64_t *fn_name_bits;   /* a bit per hashed name, set for fn_names: most */
    size_t fn_name_bit_mask;  /* names are not one, and fail on one bit */
    PtrMap node_of;       /* Decl* -> node index */
    /* Resolution caches. Every function of one module (or, at file level,
       of one file and namespace) resolves a name the same way, apart from
       its parameters, which fn_graph_ref checks first; `resolved` holds
       those answers and is cleared whenever the scope changes. `members`
       caches module-member lookups by name (fn_graph_member). */
    PtrMap resolved;
    PtrMap ident_fns;     /* name -> the function a bare name resolves to, cleared with `resolved` */
    PtrMap members;
    int *stack, sp;
    int next_index;
} FnGraph;

static size_t fn_name_bit(const FnGraph *g, const char *name) {
    return (size_t)((((uintptr_t)name >> 3) * (uint64_t)0x9E3779B97F4A7C15u) >> 40) &
           g->fn_name_bit_mask;
}

/* Is `name` some let's name? */
static bool fn_graph_has_fn_name(const FnGraph *g, const char *name) {
    size_t b = fn_name_bit(g, name);
    if (!(g->fn_name_bits[b >> 6] & ((uint64_t)1 << (b & 63)))) return false;
    return ptr_map_get(&g->fn_names, name, 0) != 0;
}

/* The symbol `name` resolves to in the current scope (cached), or NULL. */
static Symbol *fn_graph_resolve(FnGraph *g, const char *name) {
    intptr_t v = ptr_map_get(&g->resolved, name, 0);
    if (v) return v == RESOLVED_NONE ? NULL : (Symbol *)v;
    Symbol *s = resolve_symbol(g->ctx, name);
    ptr_map_put(&g->resolved, name, s ? (intptr_t)s : RESOLVED_NONE);
    return s;
}

/* A cached member lookup: the table it was made in and what it found. */
typedef struct {
    SymbolTable *table;
    Symbol *sym;
} MemberHit;

/* The let member `name` of a module's table, as table_lookup finds it,
   cached by name for the last table it was looked up in (a name is almost
   always looked up in one module). */
static Symbol *fn_graph_member(FnGraph *g, SymbolTable *t, const char *name) {
    MemberHit *hit = (MemberHit *)ptr_map_get(&g->members, name, 0);
    if (hit && hit->table == t) return hit->sym;
    Symbol *sym = table_lookup(t, name, DECL_LET);
    if (!hit) {
        hit = arena_alloc(g->ctx->arena, sizeof *hit);
        ptr_map_put(&g->members, name, (intptr_t)hit);
    }
    *hit = (MemberHit){ t, sym };
    return sym;
}

/* The module the module path `e` names, or NULL. Lookups are cached. */
static Symbol *fn_graph_module(FnGraph *g, Expr *e) {
    if (e->kind == EXPR_IDENT) {
        Symbol *s = fn_graph_resolve(g, e->ident.name);
        return s && s->kind == DECL_MODULE ? s : NULL;
    }
    if (e->kind == EXPR_FIELD) {
        Symbol *m = fn_graph_module(g, e->field.object);
        return m && m->members ? table_lookup(m->members, e->field.name, DECL_MODULE) : NULL;
    }
    return NULL;
}

/* The let a reference (`f`, `m.f`) names, resolved from the current scope
   without checking anything, cached, or NULL. A parameter of `fn` shadows it. */
static Symbol *fn_graph_fn_ref(FnGraph *g, Expr *e, const Expr *fn) {
    Symbol *s = NULL;
    if (e->kind == EXPR_IDENT) {
        if (is_param_name(fn, e->ident.name)) return NULL;
        s = fn_graph_resolve(g, e->ident.name);
    } else if (e->kind == EXPR_FIELD) {
        Symbol *m = fn_graph_module(g, e->field.object);
        if (m && m->members) s = fn_graph_member(g, m->members, e->field.name);
    }
    return s && s->decl && s->decl->kind == DECL_LET ? s : NULL;
}

/* The function a bare (unshadowed) name resolves to in the current scope,
   or NULL, cached: the answer fn_graph_ref gives an EXPR_IDENT of that name,
   found without reading the node. */
static Decl *fn_graph_ident_fn(FnGraph *g, const char *name) {
    intptr_t v = ptr_map_get(&g->ident_fns, name, 0);
    if (v) return v == RESOLVED_NONE ? NULL : (Decl *)v;
    Symbol *s = fn_graph_resolve(g, name);
    Decl *d = s && s->decl && s->decl->kind == DECL_LET ? s->decl : NULL;
    ptr_map_put(&g->ident_fns, name, d ? (intptr_t)d : RESOLVED_NONE);
    return d;
}

/* Record the function `e` names, if it names one. */
static void fn_graph_ref(FnGraph *g, FnNode *n, Expr *e, const Expr *fn) {
    Symbol *s = fn_graph_fn_ref(g, e, fn);
    if (s) {
        n->refs = arena_array_reserve(g->ctx->arena, n->refs, n->ref_count, &n->ref_cap,
                                      sizeof *n->refs);
        n->refs[n->ref_count++] = s->decl;
    }
}

typedef struct {
    FnGraph *g;
    FnNode *node;
    const Expr *fn;
} FnRefWalk;

/* The same references, by walking the tree: for a let the parser did not
   record them for. */
static void collect_fn_refs(Expr *e, void *wv) {
    FnRefWalk *w = wv;
    const char *name = e->kind == EXPR_IDENT ? e->ident.name :
                       e->kind == EXPR_FIELD ? e->field.name : NULL;
    if (name && fn_graph_has_fn_name(w->g, name)) fn_graph_ref(w->g, w->node, e, w->fn);
    expr_for_each_written_child(e, collect_fn_refs, w);
}

/* Each function name, for the reference filters. */
static void fn_names_add_decls(PtrMap *m, Decl **decls, int count) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        if (d->kind == DECL_LET) ptr_map_put(m, d->let.name, 1);
        else if (d->kind == DECL_MODULE)
            fn_names_add_decls(m, d->module.decls, d->module.decl_count);
    }
}

static int count_lets(Decl **decls, int count) {
    int n = 0;
    for (int i = 0; i < count; i++) {
        if (decls[i]->kind == DECL_LET) n++;
        else if (decls[i]->kind == DECL_MODULE)
            n += count_lets(decls[i]->module.decls, decls[i]->module.decl_count);
    }
    return n;
}

/* Add let `d`, with the lets its initializer names, resolved in ctx's current
   scope. Only names some let outside a function has are
   resolved: the rest (locals, mostly) cannot name one. The parser recorded
   the initializer's references (Decl.let.ref_names), so the tree is walked only
   for a let it did not. */
static void fn_graph_add(FnGraph *g, Decl *d) {
    if (!d->let.init) return;
    Symbol *sym = fn_graph_resolve(g, d->let.name);
    if (!sym || sym->decl != d || sym->type) return;
    g->nodes = arena_array_reserve(g->ctx->arena, g->nodes, g->count, &g->cap, sizeof *g->nodes);
    g->nodes[g->count++] = (FnNode){ .sym = sym, .index = -1 };
    FnNode *n = &g->nodes[g->count - 1];
    /* The lambda whose parameters hide outer names, or NULL. */
    Expr *fn = d->let.init->kind == EXPR_FUNC ? d->let.init : NULL;
    if (d->let.ref_names) {
        int field_at = 0;
        for (int i = 0; i < d->let.ref_count; i++) {
            const char *name = d->let.ref_names[i];
            bool is_field = d->let.ref_is_field[i];
            Expr *field = is_field ? d->let.ref_fields[field_at++] : NULL;
            if (!fn_graph_has_fn_name(g, name)) continue;
            if (is_field) {
                fn_graph_ref(g, n, field, fn);
                continue;
            }
            /* A bare name: resolved by name alone, without reading its node. */
            Decl *target = is_param_name(fn, name) ? NULL : fn_graph_ident_fn(g, name);
            if (target) {
                n->refs = arena_array_reserve(g->ctx->arena, n->refs, n->ref_count,
                                              &n->ref_cap, sizeof *n->refs);
                n->refs[n->ref_count++] = target;
            }
        }
    } else {
        FnRefWalk w = { g, n, fn };
        collect_fn_refs(d->let.init, &w);
    }
}

static void fn_graph_add_module(FnGraph *g, Decl *mod_decl, SymbolTable *members) {
    ptr_map_clear(&g->resolved);
    ptr_map_clear(&g->ident_fns);
    for (int i = 0; i < mod_decl->module.decl_count; i++) {
        Decl *child = mod_decl->module.decls[i];
        if (child->kind == DECL_LET) {
            fn_graph_add(g, child);
        } else if (child->kind == DECL_MODULE) {
            Symbol *sub = symtab_lookup_kind(members, child->module.name, DECL_MODULE);
            if (!sub || !sub->members) continue;
            SubmoduleFrame f;
            enter_submodule(g->ctx, sub, &f);
            fn_graph_add_module(g, child, sub->members);
            restore_scope(g->ctx, &f.saved);
            ptr_map_clear(&g->resolved);
            ptr_map_clear(&g->ident_fns);
        }
    }
}

static void fn_graph_visit(FnGraph *g, int v) {
    FnNode *n = &g->nodes[v];
    n->index = n->low = g->next_index++;
    g->stack[g->sp++] = v;
    n->on_stack = true;
    for (int i = 0; i < n->ref_count; i++) {
        int w = (int)ptr_map_get(&g->node_of, n->refs[i], -1);
        if (w < 0) continue;
        if (g->nodes[w].index < 0) {
            fn_graph_visit(g, w);
            n = &g->nodes[v];
            if (g->nodes[w].low < n->low) n->low = g->nodes[w].low;
        } else if (g->nodes[w].on_stack && g->nodes[w].index < n->low) {
            n->low = g->nodes[w].index;
        }
    }
    if (n->low != n->index) return;
    /* v roots a component: the nodes above it on the stack. */
    int start = g->sp - 1;
    while (g->stack[start] != v) start--;
    int size = g->sp - start;
    bool recursive = size >= 2, has_fn = false;
    for (int i = 0; i < n->ref_count; i++)
        recursive = recursive || n->refs[i] == n->sym->decl;
    for (int j = start; j < g->sp; j++) {
        g->nodes[g->stack[j]].on_stack = false;
        has_fn = has_fn || decl_is_function(g->nodes[g->stack[j]].sym->decl);
    }
    if (recursive && has_fn) {
        RecGroup *c = arena_alloc(g->ctx->arena, sizeof(RecGroup));
        c->members = arena_alloc(g->ctx->arena, sizeof(Symbol *) * (size_t)size);
        c->count = size;
        /* In walk order, which is node order: sort the component's nodes. */
        for (int j = start + 1; j < g->sp; j++)
            for (int k = j; k > start && g->stack[k - 1] > g->stack[k]; k--) {
                int t = g->stack[k];
                g->stack[k] = g->stack[k - 1];
                g->stack[k - 1] = t;
            }
        for (int j = start; j < g->sp; j++) {
            c->members[j - start] = g->nodes[g->stack[j]].sym;
            c->members[j - start]->decl->let.rec_group = c;
        }
    }
    g->sp = start;
}

static void find_rec_groups(CheckCtx *ctx, Program *prog) {
    FnGraph g = { .ctx = ctx };
    int fn_count = count_lets(prog->decls, prog->decl_count);
    ptr_map_init(&g.fn_names, ctx->arena, fn_count);
    ptr_map_init(&g.resolved, ctx->arena, 64);
    ptr_map_init(&g.ident_fns, ctx->arena, 64);
    ptr_map_init(&g.members, ctx->arena, 64);
    fn_names_add_decls(&g.fn_names, prog->decls, prog->decl_count);
    size_t bits = 4096;
    while (bits < (size_t)fn_count * 32) bits *= 2;   /* a few percent false positives */
    g.fn_name_bit_mask = bits - 1;
    g.fn_name_bits = arena_alloc(ctx->arena, bits / 8);
    for (int i = 0; i < g.fn_names.size; i++)
        if (g.fn_names.keys[i]) {
            size_t b = fn_name_bit(&g, g.fn_names.keys[i]);
            g.fn_name_bits[b >> 6] |= (uint64_t)1 << (b & 63);
        }
    const char *ns = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind == DECL_NAMESPACE) { ns = d->ns.name; continue; }
        if (d->kind != DECL_MODULE) continue;
        Symbol *mod_sym = symtab_lookup_module(ctx->symtab, d->module.name,
            d->module.ns_prefix ? d->module.ns_prefix : ns);
        if (!mod_sym || !mod_sym->members) continue;
        SavedCtxScope saved;
        enter_module_scope(ctx, mod_sym, &saved);
        fn_graph_add_module(&g, d, mod_sym->members);
        restore_scope(ctx, &saved);
    }
    const char *saved_ns = ctx->current_ns;
    ImportScope *saved_imports = ctx->import_scope;
    ctx->current_ns = NULL;
    ptr_map_clear(&g.resolved);
    ptr_map_clear(&g.ident_fns);
    ImportTable *scope_tbl = NULL;
    const char *scope_ns = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind == DECL_NAMESPACE) { ctx->current_ns = d->ns.name; continue; }
        if (d->kind != DECL_LET) continue;
        ImportTable *file_tbl = file_imports_find(ctx->file_scopes, d->loc.filename);
        if (file_tbl != scope_tbl || ctx->current_ns != scope_ns) {
            ptr_map_clear(&g.resolved);   /* another file's imports or namespace */
            ptr_map_clear(&g.ident_fns);
            scope_tbl = file_tbl;
            scope_ns = ctx->current_ns;
        }
        ImportScope file_import_scope = { .table = file_tbl, .parent = NULL };
        ctx->import_scope = file_tbl ? &file_import_scope : NULL;
        fn_graph_add(&g, d);
        ctx->import_scope = NULL;
    }
    ctx->current_ns = saved_ns;
    ctx->import_scope = saved_imports;

    if (g.count > 0) {
        ptr_map_init(&g.node_of, ctx->arena, g.count);
        for (int i = 0; i < g.count; i++) ptr_map_put(&g.node_of, g.nodes[i].sym->decl, i);
        g.stack = arena_alloc(ctx->arena, sizeof(int) * (size_t)g.count);
        for (int i = 0; i < g.count; i++)
            if (g.nodes[i].index < 0) fn_graph_visit(&g, i);
    }
}

/* ---- Companion clashes ----
 * A type and a module of one name pair under that name, wherever each half
 * was declared or imported (companion_of), and `T.name` reaches a member of
 * either: a variant (or an enum's `count`) or a module member. A name in both
 * halves would make `T.name` name either, so it is an error, reported where
 * the pair forms: at the import that completes it, else at the inner half's
 * declaration (the clashing member, or the clashing variant). Each level of
 * scope (a module, a file's imports, the global table) is visited once with
 * the scope it sees, and a pair is judged at the level holding its inner
 * half, using the lookup `.` uses, so no pair is missed or judged twice. */

typedef enum { CLASH_AT_MEMBER, CLASH_AT_VARIANT, CLASH_AT_IMPORT } ClashSite;

typedef struct { Symbol *type, *mod; } SeenPair;
typedef struct { SeenPair *items; int count, cap; } SeenPairs;

/* The variant of type `t` named `name` (a union's or an enum's), with its
 * declaration in *loc; false when there is none. */
static bool type_variant_named(Type *t, const char *name, SrcLoc *loc) {
    if (t && t->kind == TYPE_UNION) {
        for (int i = 0; i < t->unio.variant_count; i++)
            if (strcmp(t->unio.variants[i].name, name) == 0) {
                *loc = t->unio.variants[i].loc;
                return true;
            }
    } else if (t && t->kind == TYPE_ENUM) {
        for (int i = 0; i < t->enu.variant_count; i++)
            if (strcmp(t->enu.variants[i].name, name) == 0) {
                *loc = t->enu.variants[i].loc;
                return true;
            }
    }
    return false;
}

/* Report each name both halves of the pair `ty` + `mod` define, at `site`
 * (`import_loc` for an import). */
static void report_pair_clashes(Symbol *ty, Symbol *mod, ClashSite site,
                                SrcLoc import_loc) {
    Type *t = ty->type;
    const char *tn = type_name(t);
    const char *kind = t->kind == TYPE_ENUM ? "enum" : "union";
    for (int i = 0; i < mod->members->count; i++) {
        Symbol *m = &mod->members->symbols[i];
        SrcLoc vloc = {0};
        bool variant = type_variant_named(t, m->name, &vloc);
        bool count = !variant && t->kind == TYPE_ENUM &&
                     type_enum_count_is(t, m->name);
        if (!variant && !count) continue;
        SrcLoc at = site == CLASH_AT_IMPORT ? import_loc
                  : site == CLASH_AT_MEMBER && m->decl ? m->decl->loc
                  : variant && vloc.line ? vloc
                  : ty->decl ? ty->decl->loc : import_loc;
        if (site == CLASH_AT_IMPORT && count)
            diag_error(at, "this import pairs enum '%s' with a module of the "
                "same name, whose member 'count' would clash with '%s.count', "
                "the number of variants; import one of them under another name",
                tn, ty->name);
        else if (site == CLASH_AT_IMPORT)
            diag_error(at, "this import pairs %s '%s' with a module of the same "
                "name, and '%s' is both a variant of the %s and a member of the "
                "module, so '%s.%s' would name either; import one of them under "
                "another name", kind, tn, m->name, kind, ty->name, m->name);
        else if (count)
            diag_error(at, "'count' is a member of the companion module of enum "
                "'%s', where '%s.count' is the number of variants; rename the "
                "member", tn, ty->name);
        else
            diag_error(at, "'%s' is both a variant of %s '%s' and a member of its "
                "companion module, so '%s.%s' would name either; rename one",
                m->name, kind, tn, ty->name, m->name);
    }
}

/* Judge the pair `cand` belongs to, seen from the scope ctx is set to, if
 * `cand` is the half that name resolution finds there for its kind. */
static void judge_pair(CheckCtx *ctx, Symbol *cand, const char *name, ClashSite site,
                       SrcLoc import_loc, SeenPairs *seen) {
    Symbol *ty = resolve_name(ctx, name, ANY_TYPE_KIND).sym;
    Symbol *mod = resolve_name(ctx, name, DECL_MODULE).sym;
    if (!ty || !mod || (cand != ty && cand != mod)) return;
    if (!ty->type || !mod->members) return;
    if (ty->type->kind != TYPE_UNION && ty->type->kind != TYPE_ENUM) return;
    for (int i = 0; i < seen->count; i++)
        if (seen->items[i].type == ty && seen->items[i].mod == mod) return;
    SeenPair p = { ty, mod };
    DA_APPEND(seen->items, seen->count, seen->cap, p);
    report_pair_clashes(ty, mod, site, import_loc);
}

/* One level of scope, as ctx sees it: the pairs whose inner half is one of
 * `imports` (imports first, as they complete a pair the declarations began)
 * or one of `members`. */
static void judge_level(CheckCtx *ctx, SymbolTable *members, ImportTable *imports) {
    SeenPairs seen = {0};
    for (int i = 0; imports && i < imports->count; i++) {
        ImportRef *ref = &imports->entries[i];
        if (ref->kind == DECL_MODULE || is_type_decl_kind(ref->kind))
            judge_pair(ctx, ref->sym, ref->local_name, CLASH_AT_IMPORT, ref->loc, &seen);
    }
    for (int i = 0; members && i < members->count; i++) {
        Symbol *m = &members->symbols[i];
        if (m->kind == DECL_MODULE)
            judge_pair(ctx, m, m->name, CLASH_AT_MEMBER, (SrcLoc){0}, &seen);
    }
    for (int i = 0; members && i < members->count; i++) {
        Symbol *m = &members->symbols[i];
        if (is_type_decl_kind(m->kind))
            judge_pair(ctx, m, m->name, CLASH_AT_VARIANT, (SrcLoc){0}, &seen);
    }
    free(seen.items);
}

/* A module's level, then each nested module's, each in the scope it sees. */
static void judge_module_levels(CheckCtx *ctx, Symbol *mod) {
    judge_level(ctx, mod->members, mod->imports);
    for (int i = 0; i < mod->members->count; i++) {
        Symbol *sub = &mod->members->symbols[i];
        if (sub->kind != DECL_MODULE || !sub->members) continue;
        SubmoduleFrame f;
        enter_submodule(ctx, sub, &f);
        judge_module_levels(ctx, sub);
        restore_scope(ctx, &f.saved);
    }
}

/* The namespace file `filename` declares (NULL for global::). */
static const char *file_namespace(Program *prog, const char *filename) {
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind != DECL_NAMESPACE) continue;
        if (!filename || (d->loc.filename && strcmp(d->loc.filename, filename) == 0))
            return d->ns.name;
    }
    return NULL;
}

static void check_companion_clashes(CheckCtx *ctx, Program *prog,
                                    FileImportScopes *file_scopes) {
    SavedCtxScope saved;
    save_scope(ctx, &saved);
    /* The global table, each top-level name in its own namespace. */
    ctx->module_symtab = NULL;
    ctx->parent_modules = NULL;
    ctx->import_scope = NULL;
    SeenPairs seen = {0};
    for (int i = 0; i < ctx->symtab->count; i++) {
        Symbol *s = &ctx->symtab->symbols[i];
        if (s->kind != DECL_MODULE) continue;
        ctx->current_ns = s->ns_prefix;
        judge_pair(ctx, s, s->name, CLASH_AT_MEMBER, (SrcLoc){0}, &seen);
    }
    for (int i = 0; i < ctx->symtab->count; i++) {
        Symbol *s = &ctx->symtab->symbols[i];
        if (!is_type_decl_kind(s->kind)) continue;
        ctx->current_ns = s->ns_prefix;
        judge_pair(ctx, s, s->name, CLASH_AT_VARIANT, (SrcLoc){0}, &seen);
    }
    free(seen.items);
    /* Each file's imports, over the global table of its namespace. */
    for (int i = 0; file_scopes && i < file_scopes->count; i++) {
        FileImportScope *fs = &file_scopes->scopes[i];
        ImportScope scope = { .table = &fs->imports, .parent = NULL };
        ctx->import_scope = &scope;
        ctx->current_ns = file_namespace(prog, fs->filename);
        judge_level(ctx, NULL, &fs->imports);
        ctx->import_scope = NULL;
    }
    /* Each module, at every depth. */
    const char *ns = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind == DECL_NAMESPACE) { ns = d->ns.name; continue; }
        if (d->kind != DECL_MODULE) continue;
        Symbol *mod = symtab_lookup_module(ctx->symtab, d->module.name,
            d->module.ns_prefix ? d->module.ns_prefix : ns);
        if (!mod || !mod->members) continue;
        SavedCtxScope ms;
        enter_module_scope(ctx, mod, &ms);
        judge_module_levels(ctx, mod);
        restore_scope(ctx, &ms);
    }
    restore_scope(ctx, &saved);
}

Symbol *pass2_companion_module_at(SymbolTable *symtab, FileImportScopes *file_scopes,
                                  InternTable *intern, Symbol *mod,
                                  ImportTable *file_imports, const char *ns,
                                  Symbol *type_sym, const char *name) {
    if (!type_sym || !type_sym->decl || !name) return NULL;
    Arena tmp;
    arena_init(&tmp);
    CheckCtx ctx = { .symtab = symtab, .arena = &tmp, .intern = intern,
                     .file_scopes = file_scopes };
    SavedCtxScope saved;
    ImportScope fs = { .table = file_imports, .parent = NULL };
    if (mod && mod->members) {
        enter_module_scope(&ctx, mod, &saved);
    } else {
        ctx.import_scope = file_imports ? &fs : NULL;
        ctx.current_ns = ns;
    }
    const char *iname = intern_cstr(intern, name);
    Symbol *ty = resolve_name(&ctx, iname, ANY_TYPE_KIND).sym;
    Symbol *comp = ty && ty->decl == type_sym->decl
                 ? companion_of(&ctx, ty, iname) : NULL;
    arena_free(&tmp);
    return comp;
}

void pass2_check(Program *prog, SymbolTable *symtab, InternTable *intern_tbl, MonoTable *mono,
                 FileImportScopes *file_scopes, Arena *arena) {
    Scope *root_scope = scope_new(arena, NULL);
    root_scope->is_global = true;

    CheckCtx ctx = {
        .symtab = symtab,
        .scope = root_scope,
        .arena = arena,
        .loop_break_type = NULL,
        .in_for = false,
        .module_symtab = NULL,
        .current_ns = NULL,
        .lambda_ctx = NULL,
        .is_top_level_init = false,
        .in_static_init = false,
        .mono_table = mono,
        .intern = intern_tbl,
        .import_scope = NULL,
        .on_demand_visited = NULL,
        .file_scopes = file_scopes,
    };
    GenGraph gen_graph = { .symtab = symtab, .intern = intern_tbl, .arena = arena };
    ctx.gen_graph = &gen_graph;

    /* Validate struct/union static_assert shapes up front: mono_register
     * evaluates them context-free, so ill-formed conditions must be rejected
     * before any instantiation. */
    sa_validate_decls(prog->decls, prog->decl_count);

    /* Pass 0: fold every type decl's fixed-array size expressions (named
     * consts, concrete arithmetic), and canonicalize the field and payload
     * types of top-level structs and unions, before any body is checked. A
     * body may instantiate a template declared later (in a later module, or
     * below it in the file), and the instance's field types must already
     * name the declarations they mean: an uncanonicalized `box<'a>` field
     * would instantiate as an unrooted `box__...` C struct. Then judge and
     * instantiate the generic types those field types name. */
    visit_type_decls(&ctx, prog, file_scopes, canonicalize_type_decl);
    visit_type_decls(&ctx, prog, file_scopes, instantiate_type_decl_fields);

    find_rec_groups(&ctx, prog);

    /* A name both halves of a type/module pair define, reported where the
     * pair forms. */
    check_companion_clashes(&ctx, prog, file_scopes);

    /* First pass: type-check all module member decls (including nested submodules) */
    const char *ns_tracker = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind == DECL_NAMESPACE) {
            ns_tracker = d->ns.name;
            continue;
        }
        if (d->kind != DECL_MODULE) continue;
        Symbol *mod_sym = symtab_lookup_module(symtab, d->module.name,
            d->module.ns_prefix ? d->module.ns_prefix : ns_tracker);
        if (!mod_sym || !mod_sym->members) continue;
        SavedCtxScope saved;
        enter_module_scope(&ctx, mod_sym, &saved);
        check_module_members(&ctx, d, mod_sym->members);
        restore_scope(&ctx, &saved);
    }

    /* Second pass: type-check top-level (non-module) decls.
     *
     * Top-level lets are treated like module members: they take priority over
     * file-level imports, consistent with the uniform rule that members beat
     * imports at every level. */
    ctx.current_ns = NULL;
    /* Each namespace's top-level lets go in a scope of their own, as its
     * modules' members do: a name declared at the top level of acme:: is in
     * scope for acme::'s files only, and another namespace reaches it by
     * import. global:: keeps the root scope. */
    typedef struct { const char *ns; Scope *scope; } NsScope;
    NsScope *ns_scopes = NULL;
    int ns_scope_count = 0;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind == DECL_NAMESPACE) {
            ctx.current_ns = d->ns.name;
            ctx.scope = root_scope;
            if (!ctx.current_ns) continue;
            int k = 0;
            while (k < ns_scope_count && ns_scopes[k].ns != ctx.current_ns) k++;
            if (k == ns_scope_count) {
                ns_scopes = xrealloc(ns_scopes, sizeof *ns_scopes * (size_t)(k + 1));
                ns_scopes[k].ns = ctx.current_ns;
                ns_scopes[k].scope = scope_new(arena, NULL);
                ns_scopes[k].scope->is_global = true;
                ns_scope_count++;
            }
            ctx.scope = ns_scopes[k].scope;
            continue;
        }
        if (d->kind == DECL_LET) {
            /* Set up file-level import scope for this decl's file */
            ImportTable *file_tbl = file_imports_find(file_scopes, d->loc.filename);
            ImportScope file_import_scope = { .table = file_tbl, .parent = NULL };
            ctx.import_scope = file_tbl ? &file_import_scope : NULL;

            check_static_let(&ctx, d);
            ctx.import_scope = NULL;
        }
    }
    free(ns_scopes);
    ctx.scope = root_scope;

    /* Validate main's signature: it must take str[] and return i32 */
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind != DECL_LET || !d->let.init) continue;
        if (strcmp(d->let.name, "main") != 0) continue;
        if (!decl_is_function(d)) {
            diag_error(d->loc, "main must be a function declared with `let`: "
                       "let main = (args: str[]) -> ...");
            break;
        }
        Expr *fn = d->let.init;
        Type *ft = d->let.resolved_type;
        if (!ft || ft->kind != TYPE_FUNC) break;
        if (type_is_error(ft)) break;
        /* Check the return type is i32 */
        if (ft->func.return_type && !type_is_error(ft->func.return_type) &&
            !type_eq(ft->func.return_type, type_int32())) {
            diag_error(d->loc, "main must return i32");
        }
        /* Check for exactly one parameter, of type str[] (a slice of u8[]) */
        if (fn->func.param_count != 1) {
            diag_error(d->loc, "main must take exactly one parameter of type str[]");
        } else {
            Type *pt = fn->func.params[0].type;
            bool is_str_slice = pt && pt->kind == TYPE_SLICE &&
                                is_str_type(pt->slice.elem);
            if (!is_str_slice) {
                diag_error(d->loc, "main parameter must be str[], got %s",
                    type_name(pt));
            }
        }
        break;
    }

    report_unknown_results(&ctx);
    report_endless_chains(&gen_graph);
    gen_graph_free(&gen_graph);
    check_infinite_size(prog, symtab);
    check_exposed_types(symtab, symtab);
    check_module_cycles(symtab);

    /* The arena belongs to the caller, which owns the AST; the types pass2
     * synthesized are referenced from the AST and are freed with it. */
}

void front_end_free(SymbolTable *symtab, InternTable *intern, MonoTable *mono,
                    FileImportScopes *file_scopes, Arena *arena) {
    symtab_free(symtab);
    file_scopes_free(file_scopes);
    free(mono->entries);
    free(mono->index);
    free(intern->entries);   /* the hash array; the strings live in the arena */
    arena_free(arena);
}
