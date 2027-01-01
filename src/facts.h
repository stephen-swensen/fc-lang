#pragma once
#include "ast.h"

/* Facts about expressions that pass2 judges by and codegen emits by. Each is
 * computed here, in one place, so both passes get the same answer: pass2 does
 * not reject what codegen would emit, and codegen does not elide a guard pass2
 * relied on. */

/* The operations the two markers govern. `unguarded` switches off the
 * value-precondition guards: float-to-int saturation, the integer
 * divide/modulo zero check, slice indexing and subslice bounds, and the range
 * check of a value stored into a bit field.
 * `checked` switches on the data-loss traps: integer `+ - *`, signed `/` (at
 * MIN / -1), signed negation, and a lossy integer narrowing cast. pass2
 * rejects a marker whose body has none of the operations it governs as
 * redundant; codegen gates exactly these on the marker, so the two cannot
 * disagree.
 *
 * `resolve` gives a node's type in the current context: NULL in pass2, where
 * a generic body's type variable counts as governed when some instantiation
 * would be (`a / b` has a zero guard at i32 and none at f64, so a marker there
 * is accepted, and is a no-op in the instances where nothing is governed);
 * codegen's substitution in an instance, where the type is concrete. */
bool facts_guard_governs(const Expr *e, Type *(*resolve)(Type *));

/* The field `name` of bit-layout struct `st` (NULL when `st` is not one or
 * has no such field). */
const StructField *facts_bits_field(Type *st, const char *name);

/* Whether storing `value` into bit field `f` checks that it fits: the field
 * is narrower than its type and the value is not a literal (pass2 judged
 * those, and folds a constant value to one). */
bool facts_bits_store_checked(const StructField *f, const Expr *value);

/* Whether the lvalue `e` lies inside a packed struct, so its address may be
 * unaligned: a field of one, or a field of a struct that is itself such a
 * field. A pointer dereference starts over (its target is aligned). */
bool facts_lvalue_in_packed(const Expr *e, Type *(*resolve)(Type *));
bool facts_overflow_governs(const Expr *e, Type *(*resolve)(Type *));

/* True if an interpolated string's buffer size is not a compile-time constant:
 * it has a %s segment (str or cstr) with no explicit precision, so its byte
 * budget depends on a runtime string length. Such an interpolation needs an
 * explicit home (a precision, alloc, or alloca); pass2 rejects a bare one.
 * Defined as the negation of interp_const_buffer_size, which codegen uses to
 * size the buffer. */
bool interp_is_runtime_sized(const Expr *e);

/* The precision N when a cstr interpolation is only a bounded copy of a str,
 * c"%.Ns{s}" in its bare stack home: one %s segment of a str with a precision
 * and no flags or width, and no literal text. -1 for any other interpolation.
 * Both backends emit it as the copy it is, min(len, N) bytes and a NUL into
 * the hoisted buffer, rather than through snprintf; a cstr reader cannot tell
 * the two apart. `resolve` as for interp_const_buffer_size. */
int interp_bounded_copy_prec(const Expr *e, Type *(*resolve)(Type *));

/* A format segment's spec (interp_spec_scan); all zero, with precision -1,
 * for a literal segment. */
void interp_seg_spec(const InterpSegment *seg, InterpSpec *out);

/* Pointer-value null-status predicates for null-sentinel options (T*?, any*?,
 * cstr?), where none is represented by a null pointer. provably_nonnull is true
 * only when a value can never be null (codegen elides the some() null-guard);
 * provably_null is true only when it is always null (pass2 rejects some(p) of
 * it). Both are false for anything uncertain, which gets a runtime guard. The
 * integer pair does the same for err(T, code), whose code may not be zero. */
bool ptr_value_provably_nonnull(const Expr *e);
bool ptr_value_provably_null(const Expr *e);
bool int_value_provably_nonzero(const Expr *e);
bool int_value_provably_zero(const Expr *e);

/* A static function is one whose code the source fixes: a declared function
 * (a `let` bound to a lambda literal, at any scope), a non-variadic extern, a
 * non-capturing lambda literal, or an immutable `let` bound to a static
 * function (Expr.ident.static_fn for a local, Decl.let.static_fn for a global
 * or module member, both set by pass2). A static function's name is a
 * constant, and only a static function can be handed to C as a function
 * pointer (`&f`, an extern callback argument). Returns the expression that
 * names the function itself (the lambda, or the identifier or member naming
 * the declared function or extern), following aliases; NULL when `e`'s
 * function is known only at run time. */
const Expr *fn_static_target(const Expr *e);

/* In a generic instance, the type argument `i` of `call` widens to: its
 * parameter's type, spelled in the type variables of the body `call` is
 * written in. NULL when the instance has nothing to widen. That is so for
 * every argument of a generic function: pass2 matched each one to its
 * parameter exactly, or widened it already, and the parameter's type names
 * the callee's own type variables. The body being emitted may use the same
 * names for other types ('a in both is the usual case), so its bindings must
 * not be applied to that type. */
Type *instance_arg_target(const Expr *call, int i);

/* If e is a resolved reference to a declared error constant (a member of an
 * `error` group, reached as `group.member`/`mod.group.member` or through an
 * import as a bare name), return the member's assigned EXPR_INT_LIT; else
 * NULL. */
const Expr *error_const_literal(const Expr *e);

/* The value of a length or count that is an integer literal, seen through
 * casts to fixed-width types (an implicit widening or a written `(i64)`), each
 * applied to the value. pass2 judges these at compile time, and only these:
 * any other run-time length is judged when the program runs. */
bool length_literal_value(const Expr *len, int64_t *out);

/* What can be wrong with the element count of `alloc(T[n])`, `alloca(T[n])`
 * and the zero-filled slices `alloc(T[] { len = n })` and
 * `alloca(T[] { len = n })`, once converted to the i64 a length is:
 *   COUNT_OK        nothing: a literal (pass2 rejected a negative one) or a
 *                   type whose values are all valid
 *   COUNT_SIGNED    it may be negative, which aborts, as a negative slice
 *                   length does
 *   COUNT_UNSIGNED  it may be past the largest i64 (u64, usize), which shows
 *                   as a negative i64: no such object can exist, so a heap
 *                   request for it fails. An alloca needs no check for it
 *                   beyond the one on its byte size. */
typedef enum { COUNT_OK, COUNT_SIGNED, COUNT_UNSIGNED } CountRisk;
CountRisk alloc_count_risk(const Expr *count);

/* The helpers the interpolation facts are built from, which the backends'
 * buffer emitters also use. */
bool interp_conv_is_unsigned(char conv, Type *t);

/* One segment's share of an interpolated string's byte budget: `bytes` when
 * constant; when `runtime` (a %s of str or cstr with no precision), the
 * string's length, at least `bytes` (its field width). */
typedef struct {
    bool runtime;
    int64_t bytes;
} InterpSegBudget;

InterpSegBudget interp_seg_budget(InterpSegment *seg, Type *t);

/* True for a %s segment whose operand (of type `t`, as the caller sees it) is
 * a str or cstr. Both backends copy such a segment's bytes rather than hand it
 * to snprintf: a str's length is the only authority on where it ends, and C's
 * %s would stop at a NUL byte inside it. */
bool interp_seg_is_string(const InterpSegment *seg, Type *t);

/* The segments a backend writes as one piece: from `from` up to the next string
 * segment (interp_seg_is_string), which is not among them. A piece is one
 * snprintf when a segment in it formats a value, else a copy of its literal
 * text and %T names. `share` is its part of the byte budget, which is the
 * number of bytes of a piece that does not format. */
typedef struct {
    int end;            /* the index past its last segment */
    bool formats;
    int64_t share;
} InterpPiece;
InterpPiece interp_piece(InterpSegment *segs, int count, int from, Type *(*resolve)(Type *));

/* The printf conversion a segment that formats an operand of type `t` is
 * written with, which the caller frees: the source's own, except an integer's
 * number conversion. That is always passed as a (unsigned) long long, so it
 * takes the `ll` length modifier, whatever the width of the target's `int`,
 * and a `%d` or `%i` of an unsigned operand is a `%u` (see
 * interp_conv_is_unsigned). A `%c` is passed as an int. */
char *interp_printf_conversion(const InterpSegment *seg, Type *t);
bool interp_const_buffer_size(Expr *e, Type *(*resolve)(Type *), int64_t *out_size);

/* Conservative "may produce an observable side effect" test: a call,
 * assignment, allocation, free, or atomic op anywhere in the tree.  Pure reads,
 * literals, and lambda values return false; control flow and statements count
 * as effects (they may contain anything).  A check that may fail (a bound, an
 * unwrap) is not one.  pass2 rejects a statement with no effect by it, and
 * codegen sequences operands by it. */
bool expr_has_side_effects(Expr *e);

/* Whether an iteration of a loop with this body may use alloca, whose memory lasts for that
 * iteration, so the loop gives it back when the iteration ends. */
bool facts_loop_allocas(Expr **body, int count);

/* The state hash(x) starts from and the multiplier that mixes each 64-bit word
 * w into it: h = (h ^ w) * HASH_MUL, then h ^= h >> 32. A last word of 0 ends
 * the hash: one step alone does not carry a word's high bits down to the low
 * ones, which pick a bucket. Both backends compute the same hash. */
#define HASH_SEED 0x243f6a8885a308d3ULL
#define HASH_MUL  0x9e3779b97f4a7c15ULL

/* The allocator an alloc or free names, or NULL for the heap: no operand, or
 * the name `heap` itself, which pass2 turned into the type's zero value. */
Expr *custom_allocator(Expr *operand);

/* Whether `e` is an address fixed when the program is built, and so itself a
 * constant: `&place` for a place in a global (a `let` or `let
 * mut` outside a function, not a function) reached by fields, tuple elements
 * and elements of an in-struct fixed array, or an element of a slice
 * literal's backing array. This is the form pass2 folds such an address to
 * (an element of a constant slice has that slice's literal as its object, and
 * every index is a literal in range). Sets *global to the global, or *backing
 * to the slice literal that owns the backing, and the other to NULL. */
struct Symbol;
bool const_address(const Expr *e, const struct Symbol **global, const Expr **backing);

/* The global a place names directly (`name`, `module.name`), when it is one
 * whose address const_address accepts. */
const struct Symbol *const_place_global(const Expr *place);

/* `e` without the guards around it. */
const Expr *skip_guards(const Expr *e);
