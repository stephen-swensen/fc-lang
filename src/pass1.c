#include "pass1.h"
#include "diag.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

/* Copy a malloc'd name array (built by type_collect_vars via DA_APPEND) into the
 * arena so it is reclaimed with the AST. These type_params arrays are aliased
 * from decl and symbol fields and never freed individually, so the language
 * server, which frees one arena per analysis, would otherwise leak them. */
static const char **arena_dup_names(Arena *a, const char **src, int n) {
    const char **out = arena_alloc(a, sizeof(const char *) * (size_t)n);
    for (int i = 0; i < n; i++) out[i] = src[i];
    return out;
}

static uint8_t *arena_dup_kinds(Arena *a, const uint8_t *src, int n) {
    uint8_t *out = arena_alloc(a, (size_t)n);
    for (int i = 0; i < n; i++) out[i] = src[i];
    return out;
}

/* Internal kind value marking an already-reported type-vs-const conflict, so
 * the fixpoint doesn't re-report it every iteration. Finalizes to GP_TYPE. */
#define GP_CONFLICT 3

static void diag_kind_conflict(SrcLoc loc, const char *var, const char *owner_name) {
    diag_error(loc, "generic parameter %s is used both as a type and as a constant in '%s'",
               var, owner_name);
}

/* The generic-parameter fields a struct and a union declaration each carry. */
typedef struct {
    bool *is_generic;
    const char ***type_params;
    int *type_param_count;
    uint8_t **param_kinds;
} GenericFields;

static Type *struct_member_type(Decl *d, int i) { return d->struc.fields[i].type; }
static Type *union_member_type(Decl *d, int i)  { return d->unio.variants[i].payload; }

/* Detect a generic struct or union: its type variables, in order of first
 * appearance in its field or payload types, are its type parameters. A second
 * registration of the same declaration (a mangled twin) shares the decl's
 * arrays, so kind-inference updates are visible through every Symbol. */
static void detect_generic(Arena *arena, Decl *d, GenericFields g,
                           Type *(*member_type)(Decl *, int), int member_count, Symbol *sym) {
    if (!*g.is_generic || !*g.param_kinds) {
        const char **vars = NULL;
        uint8_t *kinds = NULL;
        int vcount = 0, vcap = 0;
        const char *conflict = NULL;
        for (int i = 0; i < member_count; i++)
            type_collect_vars_kinds(member_type(d, i), &vars, &kinds, &vcount, &vcap, &conflict);
        (void)conflict;  /* reported once by the infer_param_kinds fixpoint */
        if (vcount > 0) {
            *g.is_generic = true;
            *g.type_params = arena_dup_names(arena, vars, vcount);
            *g.type_param_count = vcount;
            *g.param_kinds = arena_dup_kinds(arena, kinds, vcount);
        }
        free(vars);
        free(kinds);
        if (vcount == 0) return;
    }
    sym->is_generic = true;
    sym->type_params = *g.type_params;
    sym->type_param_count = *g.type_param_count;
    sym->param_kinds = *g.param_kinds;
}

static void detect_generic_struct(Arena *arena, Decl *d, Symbol *sym) {
    GenericFields g = { &d->struc.is_generic, &d->struc.type_params,
                        &d->struc.type_param_count, &d->struc.param_kinds };
    detect_generic(arena, d, g, struct_member_type, d->struc.field_count, sym);
}

static void detect_generic_union(Arena *arena, Decl *d, Symbol *sym) {
    GenericFields g = { &d->unio.is_generic, &d->unio.type_params,
                        &d->unio.type_param_count, &d->unio.param_kinds };
    detect_generic(arena, d, g, union_member_type, d->unio.variant_count, sym);
}

/* ---- Reject recursive type definitions that grow without end ----
 *
 * A generic type may refer to itself with any arguments, and the instances it
 * makes are the ones those arguments reach: its own parameters (`next:
 * node<'a>*`, or reordered, `flip: pair<'b, 'a>*`) and fixed arguments
 * (`spill: chunk<64>*`) reach finitely many. Const arguments are values, which
 * monomorphization follows (`next: s<'n / 2>*` reaches s<0>, and one that never
 * comes round, `s<'n + 1>`, is rejected there). What never closes is a type
 * parameter wrapped in another type that comes back round to itself:
 * `node<node<'a>>` puts 'a inside node<...> at every step, and so does
 * `pair<'b?, 'a>`, whose 'b feeds 'a and 'a feeds 'b. Each step is an instance
 * one constructor deeper, an infinite family that monomorphization cannot lay
 * out. It is rejected at the definition site, which gives a precise
 * diagnostic; mutual or indirect growth through other types, which this
 * direct check does not see, is caught by the instantiation limits in
 * monomorph.c.
 *
 * Runs on raw parser output before any name mangling, so self-references (still
 * TYPE_STUB with the source name) compare equal to the type's own source name. */

/* Append to `refs` every self-reference to `self_name` (with arguments) in
 * `t`, nested ones included. Recurses through every type constructor and into
 * generic type arguments, but not into a referenced struct/union's fields
 * (those belong to that type's own definition), so the walk stays within the
 * finite syntactic type tree and terminates even for recursive types. */
static void collect_self_refs(Type *t, const char *self_name,
                              Type ***refs, int *n, int *cap) {
    if (!t) return;
    Type **args = NULL;
    int argc = 0;
    const char *name = NULL;
    switch (t->kind) {
    case TYPE_POINTER:     collect_self_refs(t->pointer.pointee, self_name, refs, n, cap); return;
    case TYPE_SLICE:       collect_self_refs(t->slice.elem, self_name, refs, n, cap); return;
    case TYPE_OPTION:      collect_self_refs(t->option.inner, self_name, refs, n, cap); return;
    case TYPE_RESULT:      collect_self_refs(t->result.inner, self_name, refs, n, cap); return;
    case TYPE_FIXED_ARRAY: collect_self_refs(t->fixed_array.elem, self_name, refs, n, cap); return;
    case TYPE_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            collect_self_refs(t->func.param_types[i], self_name, refs, n, cap);
        collect_self_refs(t->func.return_type, self_name, refs, n, cap);
        return;
    case TYPE_STUB:
        name = t->stub.name; args = t->stub.type_args; argc = t->stub.type_arg_count;
        break;
    case TYPE_STRUCT:
        if (t->struc.is_tuple) {
            for (int i = 0; i < t->struc.field_count; i++)
                collect_self_refs(t->struc.fields[i].type, self_name, refs, n, cap);
            return;
        }
        name = t->struc.name; args = t->struc.type_args; argc = t->struc.type_arg_count;
        break;
    case TYPE_UNION:
        name = t->unio.name; args = t->unio.type_args; argc = t->unio.type_arg_count;
        break;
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
    if (name == self_name && argc > 0) DA_APPEND(*refs, *n, *cap, t);
    for (int i = 0; i < argc; i++)
        collect_self_refs(args[i], self_name, refs, n, cap);
}

/* Visit each type parameter `t` uses as a type, with whether it is wrapped in
 * a type built around it rather than being `t` itself: `visit(q, wrapped)`
 * with q its index in `params`. Array sizes and const expressions are values,
 * not walked. */
typedef struct {
    const char **params;
    int pc;
    void (*visit)(int q, bool wrapped, void *ctx);
    void *ctx;
} ParamUseWalk;

static void walk_param_uses(Type *t, bool wrapped, const ParamUseWalk *w) {
    if (!t) return;
    switch (t->kind) {
    case TYPE_TYPE_VAR:
        for (int q = 0; q < w->pc; q++)
            if (w->params[q] == t->type_var.name) w->visit(q, wrapped, w->ctx);
        return;
    case TYPE_POINTER:     walk_param_uses(t->pointer.pointee, true, w); return;
    case TYPE_SLICE:       walk_param_uses(t->slice.elem, true, w); return;
    case TYPE_OPTION:      walk_param_uses(t->option.inner, true, w); return;
    case TYPE_RESULT:      walk_param_uses(t->result.inner, true, w); return;
    case TYPE_FIXED_ARRAY: walk_param_uses(t->fixed_array.elem, true, w); return;
    case TYPE_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            walk_param_uses(t->func.param_types[i], true, w);
        walk_param_uses(t->func.return_type, true, w);
        return;
    case TYPE_STUB:
        for (int i = 0; i < t->stub.type_arg_count; i++)
            walk_param_uses(t->stub.type_args[i], true, w);
        return;
    case TYPE_STRUCT:
        if (t->struc.is_tuple) {
            for (int i = 0; i < t->struc.field_count; i++)
                walk_param_uses(t->struc.fields[i].type, true, w);
            return;
        }
        for (int i = 0; i < t->struc.type_arg_count; i++)
            walk_param_uses(t->struc.type_args[i], true, w);
        return;
    case TYPE_UNION:
        for (int i = 0; i < t->unio.type_arg_count; i++)
            walk_param_uses(t->unio.type_args[i], true, w);
        return;
    CASE_TYPE_PRIMITIVES:
    case TYPE_ENUM:
    case TYPE_ANY_PTR:
    case TYPE_CONST_INT:
    case TYPE_CONST_EXPR:
    case TYPE_ERROR:
    case TYPE_NEVER:
    case TYPE_UNRESOLVED:
    case TYPE_COUNT:
        return;
    }
}

/* flows[q * pc + i]: parameter q's argument flows into position i of the next
 * instance, through some self-reference. */
typedef struct { bool *flows; int pc; int pos; } FlowCtx;

static void note_flow(int q, bool wrapped, void *ctx) {
    (void)wrapped;
    FlowCtx *f = ctx;
    f->flows[q * f->pc + f->pos] = true;
}

/* The first parameter found wrapped in an argument and coming back round to
 * itself (reaches[pos * pc + q]: position pos flows on to q). */
typedef struct { const bool *reaches; int pc; int pos; int grows; } GrowCtx;

static void note_growth(int q, bool wrapped, void *ctx) {
    GrowCtx *g = ctx;
    if (wrapped && g->grows < 0 && (q == g->pos || g->reaches[g->pos * g->pc + q]))
        g->grows = q;
}

static void check_type_def_recursion(Decl *d) {
    const char **params = NULL;
    int pc = 0, pcap = 0;
    const char *self_name = NULL;

    if (d->kind == DECL_STRUCT) {
        if (d->struc.is_extern) return;
        self_name = d->struc.name;
        for (int i = 0; i < d->struc.field_count; i++)
            type_collect_vars(d->struc.fields[i].type, &params, &pc, &pcap);
    } else if (d->kind == DECL_UNION) {
        self_name = d->unio.name;
        for (int i = 0; i < d->unio.variant_count; i++)
            type_collect_vars(d->unio.variants[i].payload, &params, &pc, &pcap);
    } else {
        return;
    }
    if (pc == 0) { free(params); return; }  /* not generic: no self-reference with arguments */

    /* Every self-reference, and the field or variant each is in. */
    Type **refs = NULL;
    const char **members = NULL;
    int nrefs = 0, rcap = 0, mn = 0, mcap = 0;
    int nmembers = d->kind == DECL_STRUCT ? d->struc.field_count : d->unio.variant_count;
    for (int m = 0; m < nmembers; m++) {
        if (d->kind == DECL_STRUCT)
            collect_self_refs(d->struc.fields[m].type, self_name, &refs, &nrefs, &rcap);
        else
            collect_self_refs(d->unio.variants[m].payload, self_name, &refs, &nrefs, &rcap);
        const char *member = d->kind == DECL_STRUCT ? d->struc.fields[m].name
                                                    : d->unio.variants[m].name;
        while (mn < nrefs) DA_APPEND(members, mn, mcap, member);
    }

    /* Which positions each parameter's argument reaches, over any number of
     * steps through the self-references (a transitive closure). A reference
     * with the wrong number of arguments is reported where it is resolved. */
    bool *reaches = calloc((size_t)(pc * pc), sizeof(bool));
    FlowCtx flow = { reaches, pc, 0 };
    ParamUseWalk fw = { params, pc, note_flow, &flow };
    for (int r = 0; r < nrefs; r++) {
        Type **args = refs[r]->kind == TYPE_STUB ? refs[r]->stub.type_args
                    : refs[r]->kind == TYPE_STRUCT ? refs[r]->struc.type_args
                    : refs[r]->unio.type_args;
        int argc = refs[r]->kind == TYPE_STUB ? refs[r]->stub.type_arg_count
                 : refs[r]->kind == TYPE_STRUCT ? refs[r]->struc.type_arg_count
                 : refs[r]->unio.type_arg_count;
        if (argc != pc) continue;
        for (flow.pos = 0; flow.pos < pc; flow.pos++)
            walk_param_uses(args[flow.pos], false, &fw);
    }
    for (int k = 0; k < pc; k++)
        for (int i = 0; i < pc; i++)
            if (reaches[i * pc + k])
                for (int j = 0; j < pc; j++)
                    if (reaches[k * pc + j]) reaches[i * pc + j] = true;

    /* A parameter wrapped in a position whose argument flows back round to it. */
    const char *bad = NULL;
    GrowCtx grow = { reaches, pc, 0, -1 };
    ParamUseWalk gw = { params, pc, note_growth, &grow };
    for (int r = 0; r < nrefs && !bad; r++) {
        Type **args = refs[r]->kind == TYPE_STUB ? refs[r]->stub.type_args
                    : refs[r]->kind == TYPE_STRUCT ? refs[r]->struc.type_args
                    : refs[r]->unio.type_args;
        int argc = refs[r]->kind == TYPE_STUB ? refs[r]->stub.type_arg_count
                 : refs[r]->kind == TYPE_STRUCT ? refs[r]->struc.type_arg_count
                 : refs[r]->unio.type_arg_count;
        if (argc != pc) continue;
        for (grow.pos = 0; grow.pos < pc && grow.grows < 0; grow.pos++)
            walk_param_uses(args[grow.pos], false, &gw);
        if (grow.grows >= 0) bad = members[r];
    }
    if (bad)
        diag_error(d->loc,
            "recursive type '%s' would need infinitely many instances: %s '%s' "
            "refers to '%s' with %s wrapped in another type, and that argument comes "
            "back round to %s, so each instance holds a deeper one. A generic type may "
            "refer to itself with fixed arguments or its own parameters in any order, "
            "but not with a parameter built into a type that leads back to it",
            self_name, d->kind == DECL_STRUCT ? "field" : "variant", bad, self_name,
            params[grow.grows], params[grow.grows]);
    free(reaches);
    free(refs);
    free(members);
    free(params);
}

/* Walk all struct/union definitions (descending into modules) for a
 * self-reference that grows without end. Called before pass1 mangles any
 * names. */
static void check_recursion_in_decls(Decl **decls, int count) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        if (d->kind == DECL_STRUCT || d->kind == DECL_UNION)
            check_type_def_recursion(d);
        else if (d->kind == DECL_MODULE)
            check_recursion_in_decls(d->module.decls, d->module.decl_count);
    }
}

/* True when `name` is a built-in type name (i32, str, any, char, ...). Uses
 * type_from_name, the lookup every type position consults before any user
 * declaration. */
static bool is_builtin_type_name(const char *name) {
    return name && type_from_name(name, (int)strlen(name)) != NULL;
}

/* A built-in type name is resolved before any user declaration in every type
 * and module position (a field's `: i32`, a cast target, `mod.member` property
 * lookup), so a user type or module named after one could never be reached: its
 * uses would bind to the built-in ("expected i32, got i32" on a `struct i32`,
 * "type 'i32' has no property ..." on a `module i32`). Such a declaration is
 * rejected.
 *
 * Value bindings are exempt: a `let`, parameter, or loop variable named
 * `i32`/`any`/`char` lives in a separate namespace from the type, and the
 * standard library uses the spelling (every container's `any` combinator,
 * `array_list.any(pred)`). The walk descends into modules and runs before name
 * mangling, while declaration names are still their source spellings. Import
 * aliases are checked where they are resolved, once the imported symbol's kind
 * (type/module vs value) is known. */
static void check_builtin_type_name_decls(Decl **decls, int count) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        const char *name = NULL;
        const char *what = NULL;
        switch (d->kind) {
        case DECL_STRUCT:
            name = d->struc.name;
            what = d->struc.is_c_union ? "a union" : "a struct";
            break;
        case DECL_UNION:
            name = d->unio.name;
            what = "a union";
            break;
        case DECL_ENUM:
            name = d->enu.name;
            what = "an enum";
            break;
        case DECL_MODULE:
            name = d->module.name;
            what = d->module.is_error_group ? "an error group" : "a module";
            check_builtin_type_name_decls(d->module.decls, d->module.decl_count);
            break;
        case DECL_NAMESPACE:
            name = d->ns.name;
            what = "a namespace";
            break;
        case DECL_LET:
        case DECL_IMPORT:
        case DECL_EXTERN:
        case DECL_ERROR:
            break;
        }
        if (is_builtin_type_name(name))
            diag_error(d->loc,
                "'%s' is a built-in type name and cannot be used as %s name",
                name, what);
    }
}

/* A struct's fields and a union's variants are named once each: `x.name` and
 * a pattern's `| name` find one member, the first with the name, so a second
 * could never be reached. (An enum's variants and an error group's codes have
 * the same rule, checked where their values are.) Runs before name mangling, so
 * messages show the source name. */
static void check_member_names_in_decls(Decl **decls, int count) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        if (d->kind == DECL_STRUCT) {
            StructField *f = d->struc.fields;
            for (int j = 1; j < d->struc.field_count; j++)
                for (int k = 0; k < j; k++)
                    if (f[j].name == f[k].name) {
                        diag_error(f[j].loc, "duplicate field name '%s' in %s '%s'",
                            f[j].name, d->struc.is_c_union ? "union" : "struct",
                            d->struc.name);
                        break;
                    }
        } else if (d->kind == DECL_UNION) {
            UnionVariant *v = d->unio.variants;
            for (int j = 1; j < d->unio.variant_count; j++)
                for (int k = 0; k < j; k++)
                    if (v[j].name == v[k].name) {
                        diag_error(v[j].loc, "duplicate variant name '%s' in union '%s'",
                            v[j].name, d->unio.name);
                        break;
                    }
        } else if (d->kind == DECL_MODULE) {
            check_member_names_in_decls(d->module.decls, d->module.decl_count);
        }
    }
}

/* Mark function `d` generic, and its symbol `sym`, which a `let _` lacks. */
static void detect_generic_func(Arena *arena, Decl *d, Symbol *sym) {
    if (!decl_is_function(d)) return;
    Expr *fn = d->let.init;
    const char **vars = NULL;
    uint8_t *kinds = NULL;
    int vcount = 0, vcap = 0;
    const char *conflict = NULL;

    /* Collect from explicit type vars (kind unknown until an occurrence
     * pins it; a prefix var may be used only in the body) */
    for (int i = 0; i < fn->func.explicit_type_var_count; i++) {
        if (vcount >= vcap) {
            vcap = vcap ? vcap * 2 : 8;
            vars = xrealloc(vars, (size_t)vcap * sizeof(*vars));
            kinds = xrealloc(kinds, (size_t)vcap * sizeof(*kinds));
        }
        vars[vcount] = fn->func.explicit_type_vars[i];
        kinds[vcount] = GP_UNKNOWN;
        vcount++;
    }

    /* Collect from parameter types */
    for (int i = 0; i < fn->func.param_count; i++)
        type_collect_vars_kinds(fn->func.params[i].type, &vars, &kinds, &vcount, &vcap, &conflict);
    (void)conflict;  /* reported once by the infer_param_kinds fixpoint */

    if (vcount > 0 && !sym) {
        d->let.is_generic = true;
    } else if (vcount > 0) {
        d->let.is_generic = true;
        sym->is_generic = true;
        sym->type_params = arena_dup_names(arena, vars, vcount);
        sym->type_param_count = vcount;
        sym->explicit_type_param_count = fn->func.explicit_type_var_count;
        sym->param_kinds = arena_dup_kinds(arena, kinds, vcount);
    }
    free(vars);
    free(kinds);
}

void symtab_init(SymbolTable *t) {
    *t = (SymbolTable){0};
}

/* A table below this many symbols has no index: scanning it is as fast. */
#define SYMTAB_INDEX_MIN 16

/* What a lookup matches besides the name: one declaration kind or any, and one
 * namespace prefix or any. */
#define ANY_KIND ((DeclKind)-1)
typedef struct {
    DeclKind kind;
    bool any_ns;
    const char *ns_prefix;
} SymbolFilter;

static bool symbol_matches(const Symbol *s, const char *name, SymbolFilter f) {
    return s->name == name && (f.kind == ANY_KIND || s->kind == f.kind) &&
           (f.any_ns || s->ns_prefix == f.ns_prefix);
}

static uint32_t name_hash(const char *name) {
    uint64_t x = (uint64_t)(uintptr_t)name;
    x ^= x >> 29;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 32;
    return (uint32_t)x;
}

/* The slot for `name`: the one holding it, or the empty one it would take. */
static SymbolSlot *index_slot(const SymbolTable *t, const char *name) {
    for (uint32_t i = name_hash(name) & (uint32_t)t->slot_mask; ;
         i = (i + 1) & (uint32_t)t->slot_mask) {
        SymbolSlot *slot = &t->slots[i];
        if (!slot->name || slot->name == name) return slot;
    }
}

/* Index symbol i, after every symbol before it. Only pass1 adds symbols, so
 * the index is never rebuilt while pass2 has a name cleared. */
static void index_insert(SymbolTable *t, int i) {
    const char *name = t->symbols[i].name;
    t->next_same[i] = -1;
    if (!name) return;   /* matches no lookup, as in a linear search */
    SymbolSlot *slot = index_slot(t, name);
    if (slot->name) {
        t->next_same[slot->last] = i;
        slot->last = i;
        return;
    }
    *slot = (SymbolSlot){ .name = name, .first = i, .last = i };
    t->slot_used++;
}

/* Rebuild the index with room for twice the names. */
static void index_grow(SymbolTable *t) {
    int size = t->slots ? (t->slot_mask + 1) * 2 : 32;
    while (size < t->count * 2) size *= 2;
    free(t->slots);
    t->slots = xcalloc((size_t)size, sizeof *t->slots);
    t->slot_mask = size - 1;
    t->slot_used = 0;
    for (int i = 0; i < t->count; i++) index_insert(t, i);
}

/* The first symbol of `t` alone (not the tables it is chained to) that
 * matches `name` and `f`. */
static Symbol *table_find(const SymbolTable *t, const char *name, SymbolFilter f) {
    if (!t->slots) {
        for (int i = 0; i < t->count; i++)
            if (symbol_matches(&t->symbols[i], name, f)) return &t->symbols[i];
        return NULL;
    }
    SymbolSlot *slot = index_slot(t, name);
    if (!slot->name) return NULL;
    for (int i = slot->first; i >= 0; i = t->next_same[i])
        if (symbol_matches(&t->symbols[i], name, f)) return &t->symbols[i];
    return NULL;
}

static Symbol *chain_find(SymbolTable *t, const char *name, SymbolFilter f) {
    for (; t; t = t->outer) {
        Symbol *s = table_find(t, name, f);
        if (s) return s;
    }
    return NULL;
}

Symbol *symtab_lookup(SymbolTable *t, const char *name) {
    return chain_find(t, name, (SymbolFilter){ .kind = ANY_KIND, .any_ns = true });
}

Symbol *symtab_lookup_kind(SymbolTable *t, const char *name, DeclKind kind) {
    return chain_find(t, name, (SymbolFilter){ .kind = kind, .any_ns = true });
}

/* Namespace-filtered lookup by name and kind. Returns the entry whose
 * ns_prefix pointer matches (both NULL or same interned ptr). Needed for the
 * global symtab, where top-level types may be registered under the same name
 * in several namespaces.
 *
 * The filter applies to source names only. A mangled name already spells its
 * namespace, so its alias is registered with ns_prefix=NULL and is matched from
 * every namespace (is_mangled_root_name). Filtering those would make a
 * canonicalized field stub, which carries the mangled spelling, resolvable
 * only from a file with no namespace. */
Symbol *symtab_lookup_kind_ns(SymbolTable *t, const char *name, DeclKind kind,
                               const char *ns_prefix) {
    return chain_find(t, name, (SymbolFilter){ .kind = kind,
        .any_ns = is_mangled_root_name(name), .ns_prefix = ns_prefix });
}

Symbol *symtab_lookup_ns(SymbolTable *t, const char *name, const char *ns_prefix) {
    return symtab_lookup_kind_ns(t, name, ANY_KIND, ns_prefix);
}

Symbol *symtab_add(SymbolTable *t, const char *name, DeclKind kind, Decl *decl) {
    if (t->count == t->capacity) {
        t->capacity = t->capacity ? t->capacity * 2 : 8;
        t->symbols = xrealloc(t->symbols, sizeof *t->symbols * (size_t)t->capacity);
        if (t->slots)
            t->next_same = xrealloc(t->next_same, sizeof *t->next_same * (size_t)t->capacity);
    }
    int i = t->count++;
    t->symbols[i] = (Symbol){ .name = name, .kind = kind, .decl = decl };
    if (t->slots && (t->slot_used + 1) * 2 <= t->slot_mask + 1) {
        index_insert(t, i);
    } else if (t->slots || t->count >= SYMTAB_INDEX_MIN) {
        if (!t->slots)
            t->next_same = xmalloc(sizeof *t->next_same * (size_t)t->capacity);
        index_grow(t);
    }
    return &t->symbols[i];
}

void symtab_truncate(SymbolTable *t, int count) {
    if (count >= t->count) return;
    t->count = count;
    if (!t->slots) return;
    memset(t->slots, 0, sizeof *t->slots * (size_t)(t->slot_mask + 1));
    t->slot_used = 0;
    for (int i = 0; i < count; i++) index_insert(t, i);
}

/* The twin's name is the type's own mangled name, while the source entry is
 * keyed by the name as written. Names are interned, so a pointer compare
 * suffices. */
bool symbol_is_mangled_type_twin(const Symbol *s) {
    if (!s->type) return false;
    if (s->kind == DECL_STRUCT && s->type->kind == TYPE_STRUCT)
        return s->name == s->type->struc.name;
    if (s->kind == DECL_UNION && s->type->kind == TYPE_UNION)
        return s->name == s->type->unio.name;
    if (s->kind == DECL_ENUM && s->type->kind == TYPE_ENUM)
        return s->name == s->type->enu.name;
    return false;
}

void symtab_free(SymbolTable *t) {
    for (int i = 0; i < t->count; i++) {
        Symbol *s = &t->symbols[i];
        if (s->imports) {
            free(s->imports->entries);
            free(s->imports);
        }
        if (s->members) {
            symtab_free(s->members);
            free(s->members);
        }
    }
    free(t->symbols);
    free(t->slots);
    free(t->next_same);
    *t = (SymbolTable){0};
}

void file_scopes_free(FileImportScopes *s) {
    for (int i = 0; i < s->count; i++)
        free(s->scopes[i].imports.entries);
    free(s->scopes);
    *s = (FileImportScopes){0};
}

/* ---- Import table helpers ---- */

/* Add or replace (shadow) an import ref in an import table */
static void import_table_add(ImportTable *tbl, const char *local_name,
                              DeclKind kind, Symbol *msym, SrcLoc loc) {
    /* An existing entry with the same local_name and kind is shadowed: replace
     * it. Different kinds coexist; a struct and its companion module both live
     * in the table under the same name, found by kind-specific lookup. */
    for (int i = 0; i < tbl->count; i++) {
        if (tbl->entries[i].local_name == local_name && tbl->entries[i].kind == kind) {
            tbl->entries[i].sym = msym;
            tbl->entries[i].loc = loc;
            return;
        }
    }
    ImportRef ref = { .local_name = local_name, .kind = kind, .sym = msym, .loc = loc };
    DA_APPEND(tbl->entries, tbl->count, tbl->capacity, ref);
}


ImportTable *file_imports_find(FileImportScopes *scopes, const char *filename) {
    if (!scopes || !filename) return NULL;
    for (int i = 0; i < scopes->count; i++) {
        if (scopes->scopes[i].filename == filename)
            return &scopes->scopes[i].imports;
    }
    return NULL;
}

/* Find or create a per-file import scope */
static ImportTable *get_file_imports(FileImportScopes *scopes, const char *filename) {
    ImportTable *found = file_imports_find(scopes, filename);
    if (found) return found;
    FileImportScope scope = { .filename = filename };
    DA_APPEND(scopes->scopes, scopes->count, scopes->capacity, scope);
    return &scopes->scopes[scopes->count - 1].imports;
}

/* The `from` route as written, up to but not including segment `upto`:
 * `route_path(d, 0)` is the head alone and `route_path(d, route_count)` the
 * whole path. For diagnostics, which name the route the reader wrote rather
 * than the one segment that failed. Caller frees. */
static char *route_path(const Decl *d, int upto) {
    char *s = str_sprintf("%s", d->import.from_module);
    for (int i = 0; i < upto; i++)
        s = str_appendf(s, ".%s", d->import.route[i].name);
    return s;
}

/* Process a member import (wildcard or named) into an ImportTable.
 * Handles: import * from MODULE, import NAME [as ALIAS] from MODULE.
 * Whole-module imports (import MODULE from NS::) are handled by the callers.
 *
 * Also stamps what the statement resolved to onto the Decl (import.resolved_*),
 * so the editor's hover and go-to-definition read the resolution rather than
 * repeating it. Holding these Symbol pointers is safe: imports are processed
 * after every declaration is registered, so the by-value `symbols` arrays do
 * not realloc under them. */
static void process_member_import(Decl *d, ImportTable *target,
                                  SymbolTable *symtab, const char *current_ns) {
    const char *mod_name = d->import.from_module;
    const char *from_ns = d->import.from_namespace;

    if (from_ns && strcmp(from_ns, "global") == 0) {
        diag_error(d->loc, "cannot import from 'global::'; use 'import %s from %s' instead",
            d->import.is_wildcard ? "*" : d->import.name, mod_name);
        return;
    }

    /* Look up the source module: in the named (or the current) namespace
     * only, since a non-global namespace cannot implicitly reach a
     * global-namespace module; then in the import table (a prior whole-module
     * import in the same scope may have brought it in). */
    const char *lookup_ns = from_ns ? from_ns : current_ns;
    Symbol *mod_sym = symtab_lookup_module(symtab, mod_name, lookup_ns);
    if (!mod_sym || mod_sym->kind != DECL_MODULE) {
        /* Check the target import table for a whole-module import */
        for (int k = 0; k < target->count; k++) {
            ImportRef *ref = &target->entries[k];
            if (ref->local_name == mod_name && ref->kind == DECL_MODULE) {
                mod_sym = ref->sym;
                break;
            }
        }
    }
    if (!mod_sym || mod_sym->kind != DECL_MODULE) {
        diag_error(d->loc, "unknown module '%s'", mod_name);
        return;
    }
    if (from_ns && from_ns != current_ns && mod_sym->is_private) {
        char *shown = ns_display_dup(from_ns);
        diag_error(d->loc, "cannot import from module '%s' of namespace '%s::': "
                   "it is private to that namespace", mod_name, shown);
        free(shown);
        return;
    }
    d->import.resolved_module = mod_sym;

    /* Walk the rest of a dotted route (`from a.b.c`): each segment is a module
     * member of its predecessor, the same navigation `.` performs in
     * expression position. A companion module (a struct/union/enum paired with
     * a same-named module) is a valid segment: looking the segment up by
     * DECL_MODULE selects the module half of the pair. */
    for (int i = 0; i < d->import.route_count; i++) {
        ImportRouteSeg *seg = &d->import.route[i];
        Symbol *next = symtab_lookup_kind(mod_sym->members, seg->name, DECL_MODULE);
        if (!next) {
            char *path = route_path(d, i);
            diag_error(d->loc, "module '%s' has no module '%s'", path, seg->name);
            free(path);
            return;
        }
        if (next->is_private) {
            char *path = route_path(d, i);
            diag_error(d->loc, "cannot import through private module '%s' of module '%s'",
                seg->name, path);
            free(path);
            return;
        }
        seg->sym = next;
        mod_sym = next;
    }
    /* Diagnostics below name the module the import reads from, which is the
     * whole route when there is one. NULL for the plain one-segment form, where
     * `mod_name` already spells it. */
    char *route_disp = d->import.route_count ? route_path(d, d->import.route_count) : NULL;
    if (route_disp) mod_name = route_disp;

    if (d->import.is_wildcard) {
        /* import * from MODULE: add all non-private members by their source
         * names. A type's mangled twin is no member name; it resolves from
         * anywhere already (symtab_lookup_kind_ns). */
        SymbolTable *members = mod_sym->members;
        for (int j = 0; j < members->count; j++) {
            Symbol *msym = &members->symbols[j];
            if (msym->is_private) continue;
            if (symbol_is_mangled_type_twin(msym)) continue;
            import_table_add(target, msym->name, msym->kind, msym, d->loc);
        }
    } else {
        /* import NAME [as ALIAS] from MODULE */
        Symbol *msym = symtab_lookup(mod_sym->members, d->import.name);
        if (!msym) {
            diag_error(d->loc, "module '%s' has no member '%s'",
                mod_name, d->import.name);
            goto done;
        }
        if (msym->is_private) {
            diag_error(d->loc, "cannot import private member '%s' from module '%s'",
                d->import.name, mod_name);
            goto done;
        }
        const char *import_name = d->import.alias ? d->import.alias : d->import.name;
        /* An `as` alias may not rename a type or module onto a built-in type
         * name: the alias would be unreachable, as a declaration with that name
         * would be. Value members (a `let`) are exempt, as for declarations. A
         * non-aliased import carries the name its declaration already had, which
         * was checked there. */
        if (d->import.alias && is_builtin_type_name(import_name) &&
            (msym->kind == DECL_STRUCT || msym->kind == DECL_UNION ||
             msym->kind == DECL_ENUM || msym->kind == DECL_MODULE)) {
            diag_error(d->loc,
                "import alias '%s' is a built-in type name and cannot name a type or module",
                import_name);
        }
        import_table_add(target, import_name, msym->kind, msym, d->loc);
        d->import.resolved_sym = msym;
        /* Type-associated module: if importing a type, also import its
         * associated module under the same name. */
        if (msym->kind == DECL_STRUCT || msym->kind == DECL_UNION ||
            msym->kind == DECL_ENUM) {
            Symbol *assoc_mod = symtab_lookup_kind(mod_sym->members,
                d->import.name, DECL_MODULE);
            if (assoc_mod && !assoc_mod->is_private) {
                import_table_add(target, import_name, DECL_MODULE, assoc_mod, d->loc);
                d->import.resolved_companion = assoc_mod;
            }
        }
    }
done:
    free(route_disp);
}

/* `t` alone, without the tables it is chained to: a copy in *view whose
 * `outer` is NULL. A redefinition is a second declaration in the same table,
 * and a newer table's type of any kind shadows an older one's. */
static SymbolTable *own_table(SymbolTable *t, SymbolTable *view) {
    *view = *t;
    view->outer = NULL;
    return view;
}

Symbol *symtab_lookup_type(SymbolTable *t, const char *name) {
    for (; t; t = t->outer) {
        SymbolTable v;
        SymbolTable *own = own_table(t, &v);
        Symbol *s = symtab_lookup_kind(own, name, DECL_STRUCT);
        if (!s) s = symtab_lookup_kind(own, name, DECL_UNION);
        if (!s) s = symtab_lookup_kind(own, name, DECL_ENUM);
        if (s) return s;
    }
    return NULL;
}

/* Find a module symbol by name and namespace prefix (both NULL or the same
 * interned pointer). */
Symbol *symtab_lookup_module(SymbolTable *t, const char *name, const char *ns_prefix) {
    return chain_find(t, name, (SymbolFilter){ .kind = DECL_MODULE,
                                               .ns_prefix = ns_prefix });
}

/* Build a mangled name: prefix__name
 * Uses __ (double underscore) to separate namespace/module hierarchy levels.
 * This avoids collisions between e.g. namespace foo:: module bar (foo__bar)
 * and global module foo_bar (foo_bar). */
static const char *make_mangled(InternTable *intern, const char *prefix, const char *name) {
    return intern_sprintf(intern, "%s__%s", prefix, name);
}

/* The C name of a `let _` declared under `prefix`. It binds no name, so it is
 * numbered instead: any number of them are emitted side by side, and since an
 * FC name holds no "__", no declared name mangles to `prefix____<n>`. */
static const char *wildcard_c_name(InternTable *intern, const char *prefix) {
    static int count;
    return intern_sprintf(intern, "%s____%d", prefix, count++);
}

/* The mangling prefix for a declaration path rooted at namespace `ns` (NULL =
 * the implicit global namespace).
 *
 * Every user-declared name that reaches C file scope is rooted at `fc__`: a
 * file-scope decl is `fc__name`, a module member `fc__mod__name`, a namespaced
 * one `fc__ns__mod__name`. Rooting the whole path, not only file-scope decls,
 * is what makes a module or namespace named `fc` just another path component
 * (`fc__fc__counter`) instead of a prefix that mangles its members onto the
 * same `fc__<name>` as a file-scope decl.
 *
 * Conversely, since every user declaration's C name starts with `fc__`, a
 * compiler-derived spelling that does not (`fc_str`, `fc_eq_*`, `fc_tag_*`,
 * `_l_x_3`) cannot collide with one.
 *
 * An interactive session roots each statement's global declarations at a
 * root of its own (pass1_set_global_root), `fc__<n>`: a numeric component,
 * which no identifier spells, so it cannot meet a namespace or module path. */
static const char *g_global_root;

void pass1_set_global_root(const char *root) { g_global_root = root; }

static const char *mangle_root(InternTable *intern, const char *ns) {
    return ns ? make_mangled(intern, "fc", ns) : g_global_root ? g_global_root : "fc";
}

/* Canonicalize the stub names in a field type that name a sibling type.
 * Walks through compound type wrappers and, for each TYPE_STUB that names a
 * struct, union or enum among the module's members, updates the stub's name
 * to the canonical mangled form, which resolves from anywhere. Only the name
 * changes: type_args are kept and the stub is not replaced by the full type,
 * so no circular references arise (`next: node*` in `struct node`). Mutates
 * the type in place.
 *
 * This early pass covers only a module's own members, which is what pass1's
 * kind inference needs to find a referenced generic by name. pass2's
 * canonicalize_field_stubs completes the job (imported names, unknown-type
 * errors, size folding) before any body is checked. */
static void canonicalize_stub_names(Type *t, SymbolTable *members) {
    if (!t) return;
    switch (t->kind) {
    case TYPE_POINTER: canonicalize_stub_names(t->pointer.pointee, members); return;
    case TYPE_SLICE:   canonicalize_stub_names(t->slice.elem, members); return;
    case TYPE_OPTION:  canonicalize_stub_names(t->option.inner, members); return;
    case TYPE_RESULT:  canonicalize_stub_names(t->result.inner, members); return;
    case TYPE_FIXED_ARRAY: canonicalize_stub_names(t->fixed_array.elem, members); return;
    case TYPE_FUNC:
        for (int i = 0; i < t->func.param_count; i++)
            canonicalize_stub_names(t->func.param_types[i], members);
        canonicalize_stub_names(t->func.return_type, members);
        return;
    case TYPE_STUB:
        for (int i = 0; i < t->stub.type_arg_count; i++)
            canonicalize_stub_names(t->stub.type_args[i], members);
        if (t->stub.name) {
            /* Stubs are kind-agnostic */
            Symbol *sym = symtab_lookup_kind(members, t->stub.name, DECL_STRUCT);
            if (!sym)
                sym = symtab_lookup_kind(members, t->stub.name, DECL_UNION);
            if (!sym && t->stub.type_arg_count == 0)
                sym = symtab_lookup_kind(members, t->stub.name, DECL_ENUM);
            if (sym && sym->type) {
                const char *canon, *qname;
                if (sym->type->kind == TYPE_STRUCT) {
                    canon = sym->type->struc.name;
                    qname = sym->type->struc.qualified_name;
                } else if (sym->type->kind == TYPE_UNION) {
                    canon = sym->type->unio.name;
                    qname = sym->type->unio.qualified_name;
                } else {
                    canon = sym->type->enu.name;
                    qname = sym->type->enu.qualified_name;
                }
                if (canon != t->stub.name) {
                    t->stub.name = canon;
                    if (qname) t->stub.qualified_name = qname;
                }
            }
        }
        return;
    case TYPE_STRUCT:
        /* Don't recurse into fields of real struct types */
        return;
    case TYPE_UNION:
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

/* Resolve non-generic type stubs in a type tree against a module's members.
 * Walks through pointers, slices, options, results, fixed arrays and function
 * types, replacing each TYPE_STUB with the sibling type it names (the nodes
 * above a replacement are copied, not mutated). This is how extern signatures
 * and constants refer to sibling types in the same module. A field type
 * keeps its stubs (canonicalize_stub_names): a type that refers to itself
 * would otherwise contain itself. */
static Type *resolve_type_stubs(Arena *arena, Type *t, SymbolTable *members) {
    if (!t) return t;
    if (t->kind == TYPE_POINTER) {
        Type *inner = resolve_type_stubs(arena, t->pointer.pointee, members);
        if (inner != t->pointer.pointee) {
            Type *r = arena_alloc(arena, sizeof(Type));
            *r = *t;
            r->pointer.pointee = inner;
            return r;
        }
        return t;
    }
    if (t->kind == TYPE_SLICE) {
        Type *inner = resolve_type_stubs(arena, t->slice.elem, members);
        if (inner != t->slice.elem) {
            Type *r = arena_alloc(arena, sizeof(Type));
            *r = *t;
            r->slice.elem = inner;
            return r;
        }
        return t;
    }
    if (t->kind == TYPE_OPTION) {
        Type *inner = resolve_type_stubs(arena, t->option.inner, members);
        if (inner != t->option.inner) {
            Type *r = arena_alloc(arena, sizeof(Type));
            *r = *t;
            r->option.inner = inner;
            return r;
        }
        return t;
    }
    if (t->kind == TYPE_RESULT) {
        Type *inner = resolve_type_stubs(arena, t->result.inner, members);
        if (inner != t->result.inner) {
            Type *r = arena_alloc(arena, sizeof(Type));
            *r = *t;
            r->result.inner = inner;
            return r;
        }
        return t;
    }
    if (t->kind == TYPE_FIXED_ARRAY) {
        Type *inner = resolve_type_stubs(arena, t->fixed_array.elem, members);
        if (inner != t->fixed_array.elem) {
            Type *r = arena_alloc(arena, sizeof(Type));
            *r = *t;
            r->fixed_array.elem = inner;
            return r;
        }
        return t;
    }
    if (t->kind == TYPE_FUNC) {
        bool changed = false;
        Type **params = arena_alloc(arena, sizeof(Type*) * (size_t)t->func.param_count);
        for (int i = 0; i < t->func.param_count; i++) {
            params[i] = resolve_type_stubs(arena, t->func.param_types[i], members);
            if (params[i] != t->func.param_types[i]) changed = true;
        }
        Type *ret = resolve_type_stubs(arena, t->func.return_type, members);
        if (ret != t->func.return_type) changed = true;
        if (!changed) return t;
        Type *r = arena_alloc(arena, sizeof(Type));
        *r = *t;
        r->func.param_types = params;
        r->func.return_type = ret;
        return r;
    }
    if (t->kind == TYPE_STUB && t->stub.name && t->stub.type_arg_count == 0) {
        Symbol *sym = symtab_lookup_type(members, t->stub.name);
        if (sym && sym->type) return sym->type;
    }
    return t;
}

/* The name field of a struct, union or enum declaration. */
static const char **type_decl_name(Decl *d) {
    return d->kind == DECL_STRUCT ? &d->struc.name
         : d->kind == DECL_UNION  ? &d->unio.name
         :                          &d->enu.name;
}

/* Register a struct, union or enum declaration: build its Type and add it to
 * `tab` twice, under its source name and under its mangled C name
 * (`mangle_prefix` + "__" + name), which also becomes the declaration's name.
 * The mangled entry is what canonicalized type stubs (post-mono, or rewritten
 * by pass1) carry, so it resolves from any namespace and has no ns_prefix; the
 * source entry has `ns`. `qualified` is the display name for diagnostics. The
 * caller has checked that the name is free.
 *
 * Mangling file-scope types into `fc__` keeps a bare tag or typedef from
 * colliding at C file scope with a C keyword (`struct restrict`) or a libc
 * name (`FILE`).
 *
 * The Symbol pointers are not kept: a later symtab_add may realloc the table,
 * so resolved_sym is bound at the end of pass1 (set_type_resolved_syms). */
static Type *register_type_decl(SymbolTable *tab, InternTable *intern, Decl *d,
                                const char *mangle_prefix, const char *qualified,
                                const char *ns, bool is_private) {
    const char **name = type_decl_name(d);
    const char *src_name = *name;
    const char *mangled = make_mangled(intern, mangle_prefix, src_name);
    *name = mangled;

    Type *t = arena_alloc(intern->arena, sizeof(Type));
    switch (d->kind) {
    case DECL_STRUCT:
        t->kind = TYPE_STRUCT;
        t->struc.name = mangled;
        t->struc.qualified_name = qualified;
        t->struc.c_name = d->struc.c_name;
        t->struc.is_c_union = d->struc.is_c_union;
        t->struc.is_packed = d->struc.is_packed;
        t->struc.bits_repr = d->struc.bits_repr;
        t->struc.fields = d->struc.fields;
        t->struc.field_count = d->struc.field_count;
        break;
    case DECL_UNION:
        t->kind = TYPE_UNION;
        t->unio.name = mangled;
        t->unio.qualified_name = qualified;
        t->unio.variants = d->unio.variants;
        t->unio.variant_count = d->unio.variant_count;
        break;
    case DECL_ENUM:
        t->kind = TYPE_ENUM;
        t->enu.name = mangled;
        t->enu.qualified_name = qualified;
        t->enu.repr = d->enu.repr;
        t->enu.variants = d->enu.variants;
        t->enu.variant_count = d->enu.variant_count;
        break;
    case DECL_LET:
    case DECL_MODULE:
    case DECL_IMPORT:
    case DECL_EXTERN:
    case DECL_NAMESPACE:
    case DECL_ERROR:
        diag_fatal(d->loc, "internal: register_type_decl given a non-type declaration");
    }

    const char *names[2] = { src_name, mangled };
    for (int i = 0; i < 2; i++) {
        Symbol *sym = symtab_add(tab, names[i], d->kind, d);
        sym->ns_prefix = i == 0 ? ns : NULL;
        sym->is_private = is_private;
        sym->type = t;
        if (d->kind == DECL_STRUCT) detect_generic_struct(intern->arena, d, sym);
        else if (d->kind == DECL_UNION) detect_generic_union(intern->arena, d, sym);
    }
    return t;
}

/* Format an enum variant's canonical bits as a signed/unsigned decimal for
 * diagnostics. */
static void enum_val_str(char *buf, size_t cap, uint64_t bits, Type *repr) {
    int w = type_fixed_int_bits(repr);   /* a repr is a fixed-width integer */
    uint64_t mask = (w == 64) ? UINT64_MAX : ((1ULL << w) - 1);
    if (type_is_signed(repr) && bits > (mask >> 1)) {
        snprintf(buf, cap, "-%llu", (unsigned long long)((mask - bits) + 1));
    } else {
        snprintf(buf, cap, "%llu", (unsigned long long)bits);
    }
}

/* Resolve and validate an enum's variant values in place: C-style
 * auto-numbering (first = 0, otherwise previous + 1), normalization to
 * two's-complement bits truncated to the repr width, repr-fit checks,
 * duplicate-value/name checks, and the mandatory zero variant (zero-filled
 * memory must be a valid value, so default(E) exists). Errors are reported
 * with diag_error, and a malformed enum still ends up with well-formed values
 * so later passes never see garbage. Must run before the decl name is mangled
 * so messages show the source name. */
/* The layout rules of a bit-layout struct (`struct x of R`, each field `at` a
 * bit range of R) and of `at` anywhere else. Field types here are as written:
 * a primitive is its singleton, any named type is still a stub. */
static void validate_struct_layout(Decl *d) {
    if (d->struc.layout_checked) return;
    d->struc.layout_checked = true;
    Type *repr = d->struc.bits_repr;
    const char *sname = d->struc.name;
    if (!repr) {
        for (int i = 0; i < d->struc.field_count; i++)
            if (d->struc.fields[i].has_bits)
                diag_error(d->struc.fields[i].bits_loc, "a bit position ('at') belongs "
                    "only to a field of a bit-layout struct, declared 'struct %s of <integer type>'",
                    sname);
        return;
    }
    int rw = type_fixed_int_bits(repr);
    for (int i = 0; i < d->struc.field_count; i++) {
        StructField *f = &d->struc.fields[i];
        Type *ft = f->type;
        bool is_bool = ft && ft->kind == TYPE_BOOL;
        int tw = ft ? type_fixed_int_bits(ft) : 0;
        if (!is_bool && tw == 0) {
            diag_error(f->loc, "field '%s' of bit-layout struct '%s' must have a fixed-width "
                "integer type (i8..u64) or bool, got %s", f->name, sname,
                ft ? type_name(ft) : "?");
            continue;
        }
        if (!f->has_bits) {
            diag_error(f->loc, "field '%s' of bit-layout struct '%s' needs a bit position: "
                "'%s: %s at k' or 'at lo..hi'", f->name, sname, f->name, type_name(ft));
            continue;
        }
        if (f->bit_lo >= f->bit_hi) {
            diag_error(f->bits_loc, "bit range %d..%d of field '%s' is empty; a range is "
                "half-open, lo..hi with lo < hi", f->bit_lo, f->bit_hi, f->name);
            f->has_bits = false;
            continue;
        }
        if (f->bit_hi > rw) {
            diag_error(f->bits_loc, "bit range %d..%d of field '%s' does not fit the "
                "%d-bit backing type %s (bits 0..%d)", f->bit_lo, f->bit_hi, f->name,
                rw, type_name(repr), rw);
            f->has_bits = false;
            continue;
        }
        int w = f->bit_hi - f->bit_lo;
        if (is_bool && w != 1) {
            diag_error(f->bits_loc, "bool field '%s' takes exactly one bit ('at k'), "
                "not %d", f->name, w);
            f->has_bits = false;
            continue;
        }
        if (!is_bool && w > tw) {
            diag_error(f->bits_loc, "field '%s' spans %d bits, more than its type %s holds",
                f->name, w, type_name(ft));
            f->has_bits = false;
            continue;
        }
        for (int j = 0; j < i; j++) {
            StructField *g = &d->struc.fields[j];
            if (!g->has_bits) continue;
            if (f->bit_lo < g->bit_hi && g->bit_lo < f->bit_hi) {
                diag_error(f->bits_loc, "bit range %d..%d of field '%s' overlaps field "
                    "'%s' (%d..%d)", f->bit_lo, f->bit_hi, f->name, g->name,
                    g->bit_lo, g->bit_hi);
                break;
            }
        }
    }
}

static void resolve_enum_values(Decl *d) {
    if (d->enu.values_resolved) return;
    d->enu.values_resolved = true;
    if (!d->enu.repr) d->enu.repr = type_int32();
    Type *repr = d->enu.repr;
    const char *ename = d->enu.name;
    int w = type_fixed_int_bits(repr);   /* a repr is a fixed-width integer */
    bool sign = type_is_signed(repr);
    uint64_t mask = (w == 64) ? UINT64_MAX : ((1ULL << w) - 1);
    uint64_t max_pos = sign ? (mask >> 1) : mask;   /* largest positive value */
    uint64_t min_mag = sign ? (mask >> 1) + 1 : 0;  /* |most negative| (signed) */

    if (d->enu.variant_count == 0) {
        diag_error(d->loc, "enum '%s' must declare at least one variant", ename);
        return;
    }

    bool have_prev = false;
    uint64_t prev = 0;
    bool *any_poisoned = xcalloc((size_t)d->enu.variant_count, sizeof(bool));
    for (int i = 0; i < d->enu.variant_count; i++) {
        EnumVariant *v = &d->enu.variants[i];
        uint64_t bits = 0;
        bool poisoned = false;
        if (v->has_explicit) {
            uint64_t mag = v->value_bits;
            if (v->negative && mag > 0) {
                if (!sign) {
                    diag_error(v->loc, "enum value -%llu does not fit repr %s",
                        (unsigned long long)mag, type_name(repr));
                    poisoned = true;
                } else if (mag > min_mag) {
                    diag_error(v->loc, "enum value -%llu does not fit repr %s",
                        (unsigned long long)mag, type_name(repr));
                    poisoned = true;
                } else {
                    bits = (0 - mag) & mask;
                }
            } else {
                if (mag > max_pos) {
                    diag_error(v->loc, "enum value %llu does not fit repr %s",
                        (unsigned long long)mag, type_name(repr));
                    poisoned = true;
                } else {
                    bits = mag & mask;
                }
            }
        } else if (!have_prev) {
            bits = 0;
        } else if (prev == max_pos) {
            diag_error(v->loc, "enum value for '%s' overflows repr %s "
                "(previous variant holds the largest %s value)",
                v->name, type_name(repr), type_name(repr));
            poisoned = true;
        } else {
            bits = (prev + 1) & mask;
        }
        v->value_bits = bits;
        if (poisoned) any_poisoned[i] = true;
        prev = bits;
        have_prev = true;
    }

    bool has_zero = false;
    for (int i = 0; i < d->enu.variant_count; i++) {
        EnumVariant *vi = &d->enu.variants[i];
        if (vi->value_bits == 0) has_zero = true;
        /* `E.name` names one thing: `count` is the variant count. */
        if (strcmp(vi->name, ENUM_COUNT_PROPERTY) == 0)
            diag_error(vi->loc, "variant 'count' would hide '%s.count', the "
                "number of variants in enum '%s'; rename the variant",
                ename, ename);
        if (any_poisoned[i]) continue;  /* fit errors already reported; don't cascade */
        for (int j = 0; j < i; j++) {
            EnumVariant *vj = &d->enu.variants[j];
            if (any_poisoned[j]) continue;
            if (vi->name == vj->name) {
                diag_error(vi->loc, "duplicate variant name '%s' in enum '%s'",
                    vi->name, ename);
            } else if (vi->value_bits == vj->value_bits) {
                char valbuf[32];
                enum_val_str(valbuf, sizeof valbuf, vi->value_bits, repr);
                diag_error(vi->loc,
                    "duplicate value %s in enum '%s': variants '%s' and '%s'",
                    valbuf, ename, vj->name, vi->name);
            }
        }
    }
    if (!has_zero) {
        diag_error(d->loc, "enum '%s' must have a variant with value 0 "
            "(zero-filled memory must be a valid value; default(%s) is that variant)",
            ename, ename);
    }
    free(any_poisoned);
}

/* Build a qualified display name: prefix.name */
static const char *make_qualified(InternTable *intern, const char *prefix, const char *name) {
    return intern_sprintf(intern, "%s.%s", prefix, name);
}

/* Protocol / result-return agreement for extern function declarations (spec:
 * "Extern error protocols"): a result return requires an error protocol, a
 * protocol requires a result return, and the declared payload kind must fit
 * the protocol. The sentinel must be comparable to the raw C return (-1/0
 * need an integer or void payload, null needs a pointer), `status` carries no
 * payload (the return value is the code), and neg_errno/hresult read the code
 * out of a signed return. */
/* Whether a function type appears anywhere in `t`. A named type is declared
 * elsewhere and judged there. */
static bool type_has_func(const Type *t) {
    if (!t) return false;
    switch (t->kind) {
    case TYPE_FUNC:        return true;
    case TYPE_POINTER:     return type_has_func(t->pointer.pointee);
    case TYPE_SLICE:       return type_has_func(t->slice.elem);
    case TYPE_OPTION:      return type_has_func(t->option.inner);
    case TYPE_RESULT:      return type_has_func(t->result.inner);
    case TYPE_FIXED_ARRAY: return type_has_func(t->fixed_array.elem);
    default:               return false;
    }
}

/* Whether a callback type's own parameters and result are free of function
 * types, so a trampoline can present it to C. */
static bool callback_is_plain(const Type *ft) {
    for (int i = 0; i < ft->func.param_count; i++)
        if (type_has_func(ft->func.param_types[i])) return false;
    return !type_has_func(ft->func.return_type);
}

/* C sees a function only as a plain function pointer, which FC supplies from a
 * static function and only as a callback parameter: `(A) -> R`, or
 * `((A) -> R)?` for one that may be NULL, whose own parameters and result
 * hold no function type. Report a function type anywhere else in the
 * extern function or constant `d`. Nothing converts a C function pointer
 * into an FC function value, so a C result or field holding one is `any*`. */
static void validate_extern_fn_types(Decl *d, const char *src_name) {
    Type *t = d->ext.type;
    if (!t) return;
    if (t->kind != TYPE_FUNC) {
        if (type_has_func(t))
            diag_error(d->loc, "extern constant '%s' cannot have a function type; "
                       "declare it as any*", src_name);
        return;
    }
    for (int i = 0; i < t->func.param_count; i++) {
        Type *pt = t->func.param_types[i];
        Type *cb = pt->kind == TYPE_OPTION ? pt->option.inner : pt;
        bool ok = cb && cb->kind == TYPE_FUNC ? callback_is_plain(cb) : !type_has_func(pt);
        if (!ok)
            diag_error(d->loc, "extern function '%s' parameter %d: a function type "
                       "crosses to C only as a callback parameter, (A) -> R or "
                       "((A) -> R)?, with no function type inside it", src_name, i + 1);
    }
    if (type_has_func(t->func.return_type))
        diag_error(d->loc, "extern function '%s' cannot return a function type: C "
                   "returns a plain function pointer, which is not an FC function "
                   "value; declare the result as any*", src_name);
}

/* Report a function-typed field of the extern struct or union `d`: C holds a
 * plain function pointer there, which FC stores as any* (filled with &f). */
static void validate_extern_struct_fields(Decl *d) {
    for (int i = 0; i < d->struc.field_count; i++)
        if (type_has_func(d->struc.fields[i].type))
            diag_error(d->struc.fields[i].loc, "extern %s field '%s' cannot have a "
                       "function type: C holds a plain function pointer there; "
                       "declare it as any* and store &f",
                       d->struc.is_c_union ? "union" : "struct",
                       d->struc.fields[i].name);
}

static void validate_extern_protocol(Decl *d, const char *src_name) {
    ExternProtocol proto = d->ext.protocol;
    if (proto == EXT_PROTO_ERROR) return;  /* malformed clause already reported */
    Type *ret = d->ext.type->func.return_type;
    bool ret_result = ret && ret->kind == TYPE_RESULT;
    if (proto == EXT_PROTO_NONE) {
        if (ret_result)
            diag_error(d->loc, "extern '%s' returns %s but declares no error "
                "protocol; add `from <protocol>` after the type (errno(-1), "
                "errno(null), status, neg_errno, hresult, last_error(<sentinel>), "
                "wsa_error(-1))", src_name, type_name(ret));
        return;
    }
    if (!ret_result) {
        diag_error(d->loc, "extern '%s' declares an error protocol but returns "
            "%s, not a result type (T!)", src_name,
            ret ? type_name(ret) : "void");
        return;
    }
    Type *pay = ret->result.inner;
    bool pay_void = pay && pay->kind == TYPE_VOID;
    bool pay_int = pay && type_is_integer(pay);
    bool pay_sint = pay_int && type_is_signed(pay);
    bool pay_ptr = pay && (pay->kind == TYPE_POINTER || pay->kind == TYPE_ANY_PTR);
    switch (proto) {
    case EXT_PROTO_ERRNO_NEG1:
    case EXT_PROTO_LASTERR_NEG1:
    case EXT_PROTO_WSA_NEG1:
        if (!pay_void && !pay_sint)
            diag_error(d->loc, "extern '%s': the -1 sentinel needs a signed "
                "integer or void payload, got %s", src_name, type_name(pay));
        break;
    case EXT_PROTO_ERRNO_NULL:
    case EXT_PROTO_LASTERR_NULL:
        if (!pay_ptr)
            diag_error(d->loc, "extern '%s': the null sentinel needs a pointer "
                "payload, got %s", src_name, type_name(pay));
        break;
    case EXT_PROTO_STATUS:
        if (!pay_void)
            diag_error(d->loc, "extern '%s': the status protocol carries no "
                "payload (the return value IS the error code); declare void!, "
                "got %s", src_name, type_name(pay));
        break;
    case EXT_PROTO_NEG_ERRNO:
        if (!pay_void && !pay_sint)
            diag_error(d->loc, "extern '%s': neg_errno reads the code from a "
                "negative return; the payload must be a signed integer or void, "
                "got %s", src_name, type_name(pay));
        break;
    case EXT_PROTO_HRESULT:
        if (!pay_void && !(pay && pay->kind == TYPE_INT32))
            diag_error(d->loc, "extern '%s': hresult payload must be i32 (the "
                "success-mode HRESULT) or void, got %s", src_name, type_name(pay));
        break;
    case EXT_PROTO_LASTERR_0:
        if (!pay_void && !pay_int)
            diag_error(d->loc, "extern '%s': the 0 sentinel needs an integer "
                "or void payload, got %s", src_name, type_name(pay));
        break;
    default: break;
    }
}

/* Module members share one namespace, except that a module and a struct,
 * union or enum may share a name (the module is the type's companion). A new
 * type's name is taken by any member but a module; a new module's name by any
 * member but a type. */
static bool type_name_taken(SymbolTable *members, const char *name) {
    for (int i = 0; i < members->count; i++)
        if (members->symbols[i].name == name && members->symbols[i].kind != DECL_MODULE)
            return true;
    return false;
}

static bool module_name_taken(SymbolTable *members, const char *name) {
    for (int i = 0; i < members->count; i++) {
        DeclKind k = members->symbols[i].kind;
        if (members->symbols[i].name == name &&
            k != DECL_STRUCT && k != DECL_UNION && k != DECL_ENUM)
            return true;
    }
    return false;
}

/* The names of a comma-list import (`import a, b from m`) are separate
 * DECL_IMPORTs sharing the statement's location, so a placement error is
 * reported once for the statement, not once per name. */
static bool same_import_statement(const Decl *a, const Decl *b) {
    return a && b && a->kind == DECL_IMPORT && b->kind == DECL_IMPORT &&
           a->loc.filename == b->loc.filename &&
           a->loc.line == b->loc.line && a->loc.col == b->loc.col;
}

/* Imports come before every other declaration of a file or module body. One
 * step of a walk over a body in order, `prev` the declaration before `d` (a
 * namespace line is neither): true when `d` is an import placed after another
 * declaration, other than a later name of the import statement just before it
 * (`import a, b from m` parses to one import per name). */
static bool import_out_of_place(const Decl *d, const Decl *prev, bool *seen_other) {
    if (d->kind == DECL_NAMESPACE) return false;
    if (d->kind != DECL_IMPORT) {
        *seen_other = true;
        return false;
    }
    return *seen_other && !(prev && same_import_statement(prev, d));
}

/* The rules on what a module body may hold: a module `from` a C library holds
 * only extern declarations and every other module none, and imports come
 * before all other declarations. */
static void validate_module_body(Decl *d) {
    const char *mod_name = d->module.name;
    /* Validate: from-modules may only contain extern declarations,
     * and non-from modules may not contain extern declarations. */
    for (int j = 0; j < d->module.decl_count; j++) {
        Decl *child = d->module.decls[j];
        if (d->module.from_lib && child->kind != DECL_EXTERN &&
            !(child->kind == DECL_STRUCT && child->struc.is_extern)) {
            diag_error(child->loc,
                "module '%s' has a 'from' clause; only extern declarations are allowed",
                mod_name);
        }
        if (!d->module.from_lib && child->kind == DECL_EXTERN) {
            diag_error(child->loc,
                "extern declaration in module '%s' requires a 'from' clause on the module",
                mod_name);
        }
        if (!d->module.from_lib && child->kind == DECL_STRUCT && child->struc.is_extern) {
            diag_error(child->loc,
                "extern %s in module '%s' requires a 'from' clause on the module",
                child->struc.is_c_union ? "union" : "struct", mod_name);
        }
    }
    bool seen_other = false;
    for (int j = 0; j < d->module.decl_count; j++) {
        Decl *child = d->module.decls[j];
        if (import_out_of_place(child, j > 0 ? d->module.decls[j - 1] : NULL, &seen_other))
            diag_error(child->loc,
                "imports must appear at the top of module '%s', before other declarations",
                mod_name);
    }
}

/* Point each struct/union/enum Type in `tab` at its defining Symbol, once
 * `tab` has stopped growing. register_type_decl cannot set Type.resolved_sym
 * at registration time: every later symtab_add DA_APPENDs to the by-value
 * `symbols` array and may realloc it, leaving an earlier &symbols[i] dangling
 * for mono to read. A module's member table is final at the end of its
 * registration (finish_module_members); the global table at the end of pass1.
 * The non-NULL guard keeps a module-scoped type's resolved_sym (its member
 * Symbol) when its global-symtab alias is visited. */
static void set_type_resolved_syms(SymbolTable *tab) {
    for (int i = 0; i < tab->count; i++) {
        Symbol *s = &tab->symbols[i];
        if (s->kind == DECL_STRUCT && s->type && s->type->kind == TYPE_STRUCT
            && !s->type->struc.resolved_sym)
            s->type->struc.resolved_sym = s;
        else if (s->kind == DECL_UNION && s->type && s->type->kind == TYPE_UNION
                 && !s->type->unio.resolved_sym)
            s->type->unio.resolved_sym = s;
        else if (s->kind == DECL_ENUM && s->type && s->type->kind == TYPE_ENUM
                 && !s->type->enu.resolved_sym)
            s->type->enu.resolved_sym = s;
    }
}

/* With a module's members registered: resolve type names against sibling
 * types, bind each type to its symbol, and register the types in the global
 * table under their mangled names. */
static void finish_module_members(SymbolTable *members, InternTable *intern,
                                  SymbolTable *global_symtab) {
    /* Resolve type stubs against sibling types within the module: each
     * symbol's own type (extern function signatures, extern constants). */
    for (int j = 0; j < members->count; j++) {
        Symbol *msym = &members->symbols[j];
        if (!msym->type) continue;
        Type *resolved = resolve_type_stubs(intern->arena, msym->type, members);
        if (resolved != msym->type) {
            msym->type = resolved;
            if (msym->kind == DECL_EXTERN && msym->decl)
                msym->decl->ext.type = resolved;
        }
    }

    /* Canonicalize the stub names in struct/union field types that name
     * sibling types: parser names (e.g., "inner") become canonical mangled
     * names (e.g., "fc__m__inner"), so pass1's kind inference and codegen
     * find them without module context (see canonicalize_stub_names). */
    for (int j = 0; j < members->count; j++) {
        Symbol *msym = &members->symbols[j];
        if (!msym->type) continue;
        if (msym->type->kind == TYPE_STRUCT) {
            for (int k = 0; k < msym->type->struc.field_count; k++)
                canonicalize_stub_names(msym->type->struc.fields[k].type, members);
        }
        if (msym->type->kind == TYPE_UNION) {
            for (int k = 0; k < msym->type->unio.variant_count; k++)
                canonicalize_stub_names(msym->type->unio.variants[k].payload, members);
        }
    }

    set_type_resolved_syms(members);

    /* Register module-scoped struct/union/enum types in the global symbol table
     * under their mangled names, so resolve_type can find them from any context. */
    for (int j = 0; j < members->count; j++) {
        Symbol *msym = &members->symbols[j];
        if ((msym->kind == DECL_STRUCT || msym->kind == DECL_UNION ||
             msym->kind == DECL_ENUM) && msym->type) {
            const char *mangled_name = (msym->kind == DECL_STRUCT)
                ? msym->type->struc.name
                : (msym->kind == DECL_UNION) ? msym->type->unio.name
                                             : msym->type->enu.name;
            Symbol *gsym = symtab_add(global_symtab, mangled_name, msym->kind, msym->decl);
            gsym->type = msym->type;
            symbol_share_generic(gsym, msym);
        }
    }
}

/* Register module members: compute mangled names, populate sub-symtab */
static void register_module_members(Decl *d, const char *mangle_prefix,
                                    const char *display_prefix,
                                    SymbolTable *members, InternTable *intern,
                                    SymbolTable *global_symtab,
                                    const char *ns_prefix) {
    const char *mod_name = d->module.name;
    validate_module_body(d);
    for (int j = 0; j < d->module.decl_count; j++) {
        Decl *child = d->module.decls[j];
        switch (child->kind) {
        case DECL_LET: {
            const char *src_name = child->let.name;
            const char *mangled = decl_binds_nothing(child)
                                ? wildcard_c_name(intern, mangle_prefix)
                                : make_mangled(intern, mangle_prefix, src_name);
            child->let.codegen_name = mangled;
            child->let.is_module_member = true;
            if (decl_binds_nothing(child)) {
                /* Declares nothing, so a second one is no redefinition. */
                detect_generic_func(intern->arena, child, NULL);
            } else if (symtab_lookup(members, src_name)) {
                diag_error(child->loc,
                    d->module.is_error_group
                        ? "redefinition of '%s' in error group '%s'"
                        : "redefinition of '%s' in module '%s'",
                    src_name, mod_name);
            } else {
                Symbol *msym = symtab_add(members, src_name, DECL_LET, child);
                msym->is_private = child->is_private;
                detect_generic_func(intern->arena, child, msym);
            }
            break;
        }
        case DECL_STRUCT:
        case DECL_UNION:
        case DECL_ENUM: {
            if (child->kind == DECL_ENUM) resolve_enum_values(child);
            if (child->kind == DECL_STRUCT) validate_struct_layout(child);
            const char *src_name = *type_decl_name(child);
            if (type_name_taken(members, src_name)) {
                diag_error(child->loc, "redefinition of '%s' in module '%s'",
                    src_name, mod_name);
                break;
            }
            register_type_decl(members, intern, child, mangle_prefix,
                               make_qualified(intern, display_prefix, src_name),
                               NULL, child->is_private);
            if (child->kind == DECL_STRUCT && child->struc.is_extern)
                validate_extern_struct_fields(child);
            break;
        }
        case DECL_EXTERN: {
            const char *src_name = child->ext.alias ? child->ext.alias : child->ext.name;
            if (symtab_lookup(members, src_name)) {
                diag_error(child->loc, "redefinition of '%s' in module '%s'",
                    src_name, mod_name);
            } else {
                Symbol *msym = symtab_add(members, src_name, DECL_EXTERN, child);
                msym->type = child->ext.type;
                msym->is_private = child->is_private;
            }
            /* Validate types for extern constants (non-function externs).
             * Function-type externs are extern function declarations.
             * Constants may only have scalar or pointer types, which map
             * directly to C #define constant values. */
            Type *et = child->ext.type;
            if (et && et->kind != TYPE_FUNC) {
                const char *reason = NULL;
                switch (et->kind) {
                case TYPE_SLICE:
                case TYPE_FIXED_ARRAY:
                    reason = "slice"; break;
                case TYPE_OPTION:
                    reason = "option"; break;
                case TYPE_RESULT:
                    reason = "result"; break;
                case TYPE_STRUCT:
                    reason = "struct"; break;
                case TYPE_UNION:
                    reason = "union"; break;
                case TYPE_STUB:
                    reason = "struct"; break;  /* stubs may resolve to struct or union */
                case TYPE_VOID:
                    reason = "void"; break;
                default: break;
                }
                if (reason) {
                    diag_error(child->loc,
                        "extern constant '%s' cannot have %s type '%s'",
                        child->ext.name, reason, type_name(et));
                }
                if (child->ext.protocol != EXT_PROTO_NONE &&
                    child->ext.protocol != EXT_PROTO_ERROR) {
                    diag_error(child->loc, "extern constant '%s' cannot declare "
                        "an error protocol; protocols apply to extern functions "
                        "returning a result type (T!)", src_name);
                }
            }
            if (et && et->kind == TYPE_FUNC)
                validate_extern_protocol(child, src_name);
            validate_extern_fn_types(child, src_name);
            break;
        }
        case DECL_MODULE: {
            const char *sub_name = child->module.name;
            if (module_name_taken(members, sub_name)) {
                diag_error(child->loc, "redefinition of '%s' in module '%s'",
                    sub_name, mod_name);
                break;
            }
            Symbol *sub_sym = symtab_add(members, sub_name, DECL_MODULE, child);
            sub_sym->is_private = child->is_private;
            sub_sym->ns_prefix = ns_prefix;
            SymbolTable *sub_members = xmalloc(sizeof(SymbolTable));
            symtab_init(sub_members);
            sub_sym->members = sub_members;
            register_module_members(child, make_mangled(intern, mangle_prefix, sub_name),
                                    make_qualified(intern, display_prefix, sub_name),
                                    sub_members, intern, global_symtab, ns_prefix);
            break;
        }
        case DECL_IMPORT:
        case DECL_NAMESPACE:
        case DECL_ERROR:
            break;
        }
    }

    finish_module_members(members, intern, global_symtab);
}

/* Resolve one import declaration into `tbl`, the import table of the file or
 * module body that wrote it; `current_ns` is that body's namespace. */
static void resolve_import(Decl *d, ImportTable *tbl, SymbolTable *symtab,
                           const char *current_ns) {
    const char *mod_name = d->import.from_module;
    const char *from_ns = d->import.from_namespace;

    if (!mod_name && !from_ns) {
        /* import MODULE [as ALIAS]: bare whole-module imports are not supported.
         * Same-namespace modules are already visible by name; cross-namespace
         * modules require 'import MODULE from ns::'. */
        diag_error(d->loc,
            "bare 'import %s' is not supported; use 'import %s from ns::' for cross-namespace or access members directly",
            d->import.name, d->import.name);
        return;
    }

    if (from_ns && !mod_name) {
        if (d->import.is_wildcard) {
            diag_error(d->loc, "cannot wildcard-import from a namespace; import * works on modules only");
            return;
        }
        if (strcmp(from_ns, "global") == 0) {
            diag_error(d->loc, "cannot import from 'global::'; global-namespace modules are already visible by name");
            return;
        }
        /* import NAME from namespace:: imports a top-level symbol (module,
         * struct, union, enum or value) from another namespace. Companion
         * pairs (same-named type + module) import both entries. */
        const char *name = d->import.name;
        const char *import_name = d->import.alias ? d->import.alias : name;
        Symbol *mod = symtab_lookup_module(symtab, name, from_ns);
        Symbol *type_sym = symtab_lookup_kind_ns(symtab, name, DECL_STRUCT, from_ns);
        if (!type_sym)
            type_sym = symtab_lookup_kind_ns(symtab, name, DECL_UNION, from_ns);
        if (!type_sym)
            type_sym = symtab_lookup_kind_ns(symtab, name, DECL_ENUM, from_ns);
        Symbol *val = symtab_lookup_kind_ns(symtab, name, DECL_LET, from_ns);
        if (!mod && !type_sym && !val) {
            char *shown = ns_display_dup(from_ns);
            diag_error(d->loc, "unknown symbol '%s' in namespace '%s'", name, shown);
            free(shown);
            return;
        }
        /* A private top-level name is visible to every file of its own
         * namespace and importable from none other; a private half of a
         * companion pair stays behind. */
        if (from_ns != current_ns) {
            bool any = mod || type_sym || val;
            if (mod && mod->is_private) mod = NULL;
            if (type_sym && type_sym->is_private) type_sym = NULL;
            if (val && val->is_private) val = NULL;
            if (any && !mod && !type_sym && !val) {
                char *shown = ns_display_dup(from_ns);
                diag_error(d->loc, "cannot import '%s' from namespace '%s::': it "
                           "is private to that namespace", name, shown);
                free(shown);
                return;
            }
        }
        /* A cross-namespace whole-symbol import brings in a module and/or
         * a type, so an `as` alias onto a built-in type name would be
         * unreachable. */
        if (d->import.alias && is_builtin_type_name(import_name)) {
            diag_error(d->loc,
                "import alias '%s' is a built-in type name and cannot name a type or module",
                import_name);
        }
        if (mod) import_table_add(tbl, import_name, DECL_MODULE, mod, d->loc);
        if (type_sym) import_table_add(tbl, import_name, type_sym->kind, type_sym, d->loc);
        if (val) import_table_add(tbl, import_name, DECL_LET, val, d->loc);
        /* A companion pair imports both halves under one name; the type is
         * what the name primarily denotes, the module its companion. */
        d->import.resolved_sym = type_sym ? type_sym : val ? val : mod;
        d->import.resolved_companion = type_sym ? mod : NULL;
        return;
    }

    /* Member import (import X from M / import * from M) */
    process_member_import(d, tbl, symtab, current_ns);
}

/* Process imports for a single module symbol */
static void process_module_level_imports(Symbol *ms, SymbolTable *global_symtab) {
    Decl *mod_decl = ms->decl;
    if (!mod_decl) return;

    bool has_imports = false;
    for (int j = 0; j < mod_decl->module.decl_count; j++) {
        if (mod_decl->module.decls[j]->kind == DECL_IMPORT) {
            has_imports = true;
            break;
        }
    }
    if (!has_imports) return;

    ImportTable *imports = xmalloc(sizeof(ImportTable));
    memset(imports, 0, sizeof(ImportTable));
    ms->imports = imports;

    for (int j = 0; j < mod_decl->module.decl_count; j++) {
        Decl *d = mod_decl->module.decls[j];
        if (d->kind == DECL_IMPORT)
            resolve_import(d, imports, global_symtab, ms->ns_prefix);
    }
}

/* ---- Error-code assignment (`error` groups) --------------------------------
 * The compiler owns the error-code space: every declared error constant gets a
 * deterministic code. Fully-qualified names are sorted (strcmp) and numbered
 * sequentially from FC_ERROR_CODE_BASE. Runs at the end of pass1_collect, once
 * the whole program has been merged, by patching each synthesized member let's
 * EXPR_INT_LIT placeholder in place. The registry below backs the error_name /
 * --backtraces name tables in codegen and the .errcodes map main.c writes. */

typedef struct ErrEntry {
    const char *qualified;
    Decl *let_decl;
} ErrEntry;

static ErrEntry *g_err_entries = NULL;
static int g_err_count = 0, g_err_cap = 0;

int error_code_count(void) { return g_err_count; }

ErrorCodeInfo error_code_info(int idx) {
    ErrorCodeInfo info = { g_err_entries[idx].qualified, g_err_entries[idx].let_decl->loc };
    return info;
}

static int err_entry_cmp(const void *a, const void *b) {
    return strcmp(((const ErrEntry *)a)->qualified, ((const ErrEntry *)b)->qualified);
}

/* Collect the error-group members under module decl d, whose own display path
 * (including d's name, [ns::]mod.sub...) is display_prefix. */
static void collect_error_members(Decl *d, const char *display_prefix,
                                  InternTable *intern) {
    for (int j = 0; j < d->module.decl_count; j++) {
        Decl *child = d->module.decls[j];
        if (d->module.is_error_group) {
            if (child->kind != DECL_LET) continue;
            ErrEntry e = { make_qualified(intern, display_prefix, child->let.name), child };
            DA_APPEND(g_err_entries, g_err_count, g_err_cap, e);
        } else if (child->kind == DECL_MODULE) {
            collect_error_members(child,
                make_qualified(intern, display_prefix, child->module.name), intern);
        }
    }
}

static bool g_err_append;

void error_codes_set_append(bool append) { g_err_append = append; }

void error_codes_truncate(int count) {
    if (count < g_err_count) g_err_count = count;
}

static void assign_error_codes(Program *prog, InternTable *intern) {
    /* Rebuilt per collection (the LSP re-runs pass1 per edit), except in an
     * interactive session, where each collection adds its errors after the
     * ones before it. */
    int first = g_err_append ? g_err_count : 0;
    g_err_count = first;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind != DECL_MODULE) continue;
        const char *display;
        if (d->module.ns_prefix) {  /* stamped in register_modules */
            display = intern_sprintf(intern, "%s::%s", ns_display(intern, d->module.ns_prefix),
                                     d->module.name);
        } else {
            display = d->module.name;
        }
        collect_error_members(d, display, intern);
    }
    if (g_err_count == first) return;
    qsort(g_err_entries + first, (size_t)(g_err_count - first), sizeof(ErrEntry),
          err_entry_cmp);
    if ((int64_t)g_err_count > (int64_t)INT32_MAX - FC_ERROR_CODE_BASE) {
        diag_error(g_err_entries[first].let_decl->loc,
            "too many declared errors (%d); the error-code space is exhausted",
            g_err_count);
        return;
    }
    for (int i = first; i < g_err_count; i++)
        g_err_entries[i].let_decl->let.init->int_lit.value =
            (uint64_t)(FC_ERROR_CODE_BASE + i);
}

/* Walk modules and set the parent pointer on every member symbol (nested
 * modules, member lets and types), so an on-demand type check can recover a
 * member's enclosing module Symbol (and through it, that module's scope and
 * file-level imports) from the member alone. Called at the end of pass1, after
 * all symtab mutations, so Symbol pointers are stable. */
static void set_module_parents(SymbolTable *tab, Symbol *parent) {
    for (int i = 0; i < tab->count; i++) {
        Symbol *s = &tab->symbols[i];
        s->parent = parent;
        if (s->kind == DECL_MODULE && s->members)
            set_module_parents(s->members, s);
    }
}

/* Process imports for all top-level modules in global symtab */
static void resolve_module_imports(SymbolTable *symtab) {
    for (int i = 0; i < symtab->count; i++) {
        Symbol *ms = &symtab->symbols[i];
        if (ms->kind != DECL_MODULE) continue;
        process_module_level_imports(ms, symtab);
    }
}

/* Recursively process imports for nested submodules.
 * Each nested module Symbol carries its enclosing namespace's ns_prefix (set
 * in register_module_members), so process_module_level_imports reads the
 * namespace context from ms->ns_prefix. */
static void resolve_nested_module_imports(SymbolTable *members,
                                          SymbolTable *global_symtab) {
    for (int i = 0; i < members->count; i++) {
        Symbol *ms = &members->symbols[i];
        if (ms->kind != DECL_MODULE || !ms->members) continue;
        process_module_level_imports(ms, global_symtab);
        resolve_nested_module_imports(ms->members, global_symtab);
    }
}

/* ---- Const-generic parameter kind inference (fixpoint) ----
 *
 * A parameter's kind (type vs const) is inferred from its occurrences. Direct
 * syntactic positions are decided at collection time (type slot vs array-size
 * slot); a var appearing in another generic's type-arg slot ("wide<'n>")
 * inherits that parameter's kind from the referenced symbol. Because symbols
 * reference each other in any order (forward refs, mutual refs, cross-module),
 * this runs as a whole-symtab fixpoint after collection. Unconstrained params
 * of types finalize to GP_TYPE; function params keep GP_UNKNOWN for pass2's
 * lazy body inference (a prefix var may be used only in the body). */

typedef struct {
    SymbolTable *global;
    Symbol *owner;
    bool changed;
} KindInferCtx;

static Symbol *kind_ref_sym(SymbolTable *global, const char *name) {
    Symbol *s = symtab_lookup_kind(global, name, DECL_STRUCT);
    if (!s) s = symtab_lookup_kind(global, name, DECL_UNION);
    return s;
}

static void kind_merge(KindInferCtx *kc, const char *var, uint8_t k) {
    if (k == GP_UNKNOWN) return;
    Symbol *o = kc->owner;
    if (!o->param_kinds) return;
    for (int i = 0; i < o->type_param_count; i++) {
        if (o->type_params[i] != var) continue;
        uint8_t cur = o->param_kinds[i];
        if (cur == GP_CONFLICT || cur == k) return;
        if (cur == GP_UNKNOWN) {
            o->param_kinds[i] = k;
            kc->changed = true;
        } else {
            o->param_kinds[i] = GP_CONFLICT;
            kc->changed = true;
            diag_kind_conflict(o->decl ? o->decl->loc : (SrcLoc){0}, var, o->name);
        }
        return;
    }
}

/* The kind a bare var would take in type-arg slot `i` of a reference to
 * `named`: the referenced parameter's own kind, when known. */
static uint8_t kind_arg_slot(Type *named, int i, void *ctx) {
    KindInferCtx *kc = ctx;
    Symbol *r = NULL;
    switch (named->kind) {
    case TYPE_STUB:   r = kind_ref_sym(kc->global, named->stub.name); break;
    case TYPE_STRUCT: r = named->struc.resolved_sym; if (!r) r = kind_ref_sym(kc->global, named->struc.name); break;
    case TYPE_UNION:  r = named->unio.resolved_sym;  if (!r) r = kind_ref_sym(kc->global, named->unio.name);  break;
    default: break;
    }
    if (!r || !r->is_generic || i >= r->type_param_count) return GP_UNKNOWN;
    if (!r->param_kinds) return GP_TYPE;   /* generic with no const params */
    uint8_t k = r->param_kinds[i];
    return (k == GP_CONFLICT) ? GP_UNKNOWN : k;
}

static void kind_visit(const char *var, uint8_t kind, void *ctx) {
    kind_merge(ctx, var, kind);
}

static void kind_walk(KindInferCtx *kc, Type *t) {
    type_walk_vars(t, kind_visit, kind_arg_slot, kc);
}

static void kind_walk_sym(KindInferCtx *kc, Symbol *s) {
    if (!s->is_generic || !s->decl || !s->param_kinds) return;
    kc->owner = s;
    Decl *d = s->decl;
    if (d->kind == DECL_STRUCT) {
        for (int i = 0; i < d->struc.field_count; i++)
            kind_walk(kc, d->struc.fields[i].type);
    } else if (d->kind == DECL_UNION) {
        for (int i = 0; i < d->unio.variant_count; i++)
            kind_walk(kc, d->unio.variants[i].payload);
    } else if (decl_is_function(d)) {
        Expr *fn = d->let.init;
        for (int i = 0; i < fn->func.param_count; i++)
            kind_walk(kc, fn->func.params[i].type);
    }
}

static void kind_walk_table(KindInferCtx *kc, SymbolTable *t) {
    for (int i = 0; i < t->count; i++) {
        kind_walk_sym(kc, &t->symbols[i]);
        if (t->symbols[i].members)
            kind_walk_table(kc, t->symbols[i].members);
    }
}

static void kind_finalize_table(SymbolTable *t) {
    for (int i = 0; i < t->count; i++) {
        Symbol *s = &t->symbols[i];
        if (s->is_generic && s->param_kinds) {
            bool is_func = s->kind == DECL_LET;
            for (int j = 0; j < s->type_param_count; j++) {
                if (s->param_kinds[j] == GP_CONFLICT)
                    s->param_kinds[j] = GP_TYPE;   /* error already reported */
                else if (s->param_kinds[j] == GP_UNKNOWN && !is_func)
                    s->param_kinds[j] = GP_TYPE;   /* unconstrained */
                /* function GP_UNKNOWN entries stay: pass2's body check pins them */
            }
        }
        if (s->members) kind_finalize_table(s->members);
    }
}

/* Propagate kinds to a fixpoint. This terminates: a round that changes
 * anything tightens some parameter's kind, and a kind only tightens (unknown,
 * then type or const, then conflict), so each parameter changes at most twice. */
static void infer_param_kinds(SymbolTable *global) {
    KindInferCtx kc = { global, NULL, false };
    do {
        kc.changed = false;
        kind_walk_table(&kc, global);
    } while (kc.changed);
    kind_finalize_table(global);
}

/* ---- C name collision check ----
 *
 * Rooting every declaration path at `fc__` (see mangle_root) separates the
 * user namespace from the compiler's, but does not make the path scheme
 * injective: namespaces and module nesting both flatten onto the same `__`
 * separator, so `namespace a:: module b` and `module a = module b` spell one
 * prefix, `fc__a__b`, and their members would be emitted as one C object.
 *
 * Making the join unambiguous (length-prefixed components, as the
 * monomorphizer's type mangling uses) would cost every generated name its
 * readability, so the claim is checked instead: the first declaration to claim
 * a C name keeps it, and a second claimant is an error naming both sites. The
 * check judges the names actually emitted, so it also covers collisions of
 * shapes nobody anticipated. */
typedef struct { const char *cname; SrcLoc loc; bool is_extern; } CNameClaim;

/* Open-addressed set of claimed names, keyed by the claim itself, so the check
 * stays linear in the emitted-name count (the language server runs it on every
 * analysis of a clean file). Sized and probed like the intern table
 * (power-of-two capacity, linear probing, grow at half load); a slot is empty
 * iff its `cname` is NULL, and nothing is ever removed. */
typedef struct {
    CNameClaim *slots;
    int count, capacity;
} CNameClaims;

/* Claims are interned, so the key is the pointer, not the bytes. Allocator
 * alignment leaves the low bits constant, which linear probing would turn into
 * one long run, so the value is passed through a mixing finalizer first. */
static uint32_t cname_hash(const char *cname) {
    uint64_t x = (uint64_t)(uintptr_t)cname;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (uint32_t)x;
}

static void claims_grow(CNameClaims *cl) {
    int newcap = cl->capacity ? cl->capacity * 2 : 64;
    CNameClaim *slots = xcalloc((size_t)newcap, sizeof(CNameClaim));
    for (int i = 0; i < cl->capacity; i++) {
        if (!cl->slots[i].cname) continue;
        uint32_t idx = cname_hash(cl->slots[i].cname) & (uint32_t)(newcap - 1);
        while (slots[idx].cname) idx = (idx + 1) & (uint32_t)(newcap - 1);
        slots[idx] = cl->slots[i];
    }
    free(cl->slots);
    cl->slots = slots;
    cl->capacity = newcap;
}

static void claim_c_name(CNameClaims *cl, const char *cname, SrcLoc loc,
                         bool is_extern) {
    if (!cname) return;
    /* Grow before probing: rehashing moves every slot, so a position found
     * first would be stale. Half load keeps probe runs short. */
    if ((cl->count + 1) * 2 >= cl->capacity) claims_grow(cl);

    uint32_t idx = cname_hash(cname) & (uint32_t)(cl->capacity - 1);
    for (;;) {
        CNameClaim *e = &cl->slots[idx];
        if (!e->cname) {                        /* first claimant keeps the name */
            e->cname = cname;
            e->loc = loc;
            e->is_extern = is_extern;
            cl->count++;
            return;
        }
        /* Mangled names and token spellings share one intern table, so pointer
         * equality is the comparison for both. */
        if (e->cname == cname) {
            /* Two externs naming one C symbol is not a collision; that is how
             * a header symbol gets a second FC alias. */
            if (is_extern && e->is_extern) return;
            diag_error(loc,
                "'%s' would be emitted as the C name '%s', which the declaration at "
                "%s:%d already claims; rename one, or move it to a module path that "
                "does not flatten onto the other's",
                mangled_source_name(cname), cname,
                e->loc.filename ? e->loc.filename : "?",
                e->loc.line);
            return;
        }
        idx = (idx + 1) & (uint32_t)(cl->capacity - 1);
    }
}

static void collect_c_names(CNameClaims *cl, Decl **decls, int count) {
    for (int i = 0; i < count; i++) {
        Decl *d = decls[i];
        switch (d->kind) {
        case DECL_LET:
            /* The entry point is emitted as fc_main, outside the user
             * namespace, and has no codegen_name; a module member spelled
             * `main` is an ordinary function and does have one. A let with no
             * init never reaches C. */
            claim_c_name(cl, d->let.init ? d->let.codegen_name : NULL, d->loc, false);
            break;
        case DECL_STRUCT:
            /* An extern type is emitted under the C tag its header declares,
             * verbatim. The parser already bans a tag under the reserved
             * `fc__` root (extern_c_name_in_reserved_root); the claim here
             * backs that up. */
            claim_c_name(cl, d->struc.is_extern ? d->struc.c_name : d->struc.name,
                         d->loc, d->struc.is_extern);
            break;
        case DECL_UNION:
            claim_c_name(cl, d->unio.name, d->loc, false);
            break;
        case DECL_ENUM:
            claim_c_name(cl, d->enu.name, d->loc, false);
            break;
        case DECL_EXTERN:
            /* An extern names a C symbol verbatim, and `__` is legal there
             * (the implementation-reserved namespace uses it). The parser's
             * `fc__` root ban is what keeps `extern fc__m__counter as c` from
             * naming the same object as module member `m.counter`; this claim,
             * like the extern type's, backs it up. */
            claim_c_name(cl, d->ext.name, d->loc, true);
            break;
        case DECL_MODULE:
            collect_c_names(cl, d->module.decls, d->module.decl_count);
            break;
        case DECL_IMPORT:
        case DECL_NAMESPACE:
        case DECL_ERROR:
            break;
        }
    }
}

static void check_c_name_collisions(Program *prog) {
    /* Only judge an otherwise-clean program. The check guards against silently
     * wrong output, and a program that already has errors never reaches
     * codegen. A redefinition (the same file listed twice, a name declared
     * twice in one scope) always collides too, so running anyway would only
     * report a known mistake a second time. */
    if (diag_error_count() > 0) return;
    CNameClaims cl = { NULL, 0, 0 };
    collect_c_names(&cl, prog->decls, prog->decl_count);
    free(cl.slots);
}

/* Validate that file-level imports come before other declarations.
 * Namespace declarations are exempt (they must come first). */
static void check_imports_first(Program *prog) {
    const char *cur_file = NULL;
    bool seen_other = false;
    const Decl *prev = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->loc.filename != cur_file) {
            cur_file = d->loc.filename;
            seen_other = false;
        }
        if (import_out_of_place(d, prev, &seen_other))
            diag_error(d->loc,
                "imports must appear at the top of the file, before other declarations");
        if (d->kind != DECL_NAMESPACE) prev = d;
    }
}

/* Register every top-level module and its members, each in the namespace in
 * force where it is declared. */
static void register_modules(Program *prog, SymbolTable *symtab, InternTable *intern) {
    const char *current_ns = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];

        if (d->kind == DECL_NAMESPACE) {
            if (d->ns.name && strcmp(d->ns.name, "global") == 0) {
                diag_error(d->loc, "'global::' is the implicit default namespace and cannot be declared explicitly");
                /* Reported once: read the file as the global:: it names, so
                 * its declarations raise no errors that follow from this one. */
                d->ns.name = NULL;
            }
            current_ns = d->ns.name;
            continue;
        }

        if (d->kind != DECL_MODULE) continue;

        const char *mod_name = d->module.name;
        const char *ns_prefix = d->module.ns_prefix ? d->module.ns_prefix : current_ns;
        d->module.ns_prefix = ns_prefix;

        /* Build mangling prefix: fc__[namespace__]module (see mangle_root) */
        const char *mangle_prefix =
            make_mangled(intern, mangle_root(intern, ns_prefix), mod_name);

        /* Build display prefix for qualified names: [namespace::]module */
        const char *display_prefix;
        if (ns_prefix) {
            display_prefix = intern_sprintf(intern, "%s::%s", ns_display(intern, ns_prefix),
                                            mod_name);
        } else {
            display_prefix = mod_name;
        }

        /* A module may share its name with a struct, union or enum (its
         * companion type); a second module of that name is a redefinition. */
        SymbolTable own;
        if (symtab_lookup_module(own_table(symtab, &own), mod_name, ns_prefix)) {
            diag_error(d->loc,
                d->module.is_error_group
                    ? "redefinition of error group '%s'"
                    : "redefinition of module '%s'",
                mod_name);
            continue;
        }

        /* Register module in global symtab */
        Symbol *mod_sym = symtab_add(symtab, mod_name, DECL_MODULE, d);
        mod_sym->is_private = d->is_private;
        mod_sym->ns_prefix = ns_prefix;

        /* Create sub-symbol table for module members */
        SymbolTable *members = xmalloc(sizeof(SymbolTable));
        symtab_init(members);
        mod_sym->members = members;

        /* Walk child decls, compute mangled names, register in members */
        register_module_members(d, mangle_prefix, display_prefix, members, intern, symtab, ns_prefix);
    }
}

/* Register top-level (non-module) decls: lets, structs, unions and enums, in
 * any file under any namespace, as top-level modules are. Each is registered
 * under its namespace (ns_prefix) and mangled with the namespace's prefix, so
 * the same name may be declared in several namespaces without collision.
 * `main` is the entry point only in global::, and a namespace may not declare
 * it. A top-level `private` hides a name from other namespaces, so in
 * global::, which is never imported, it is an error. */
static void register_top_level_decls(Program *prog, SymbolTable *symtab,
                                    InternTable *intern, bool require_main) {
    const char *current_ns = NULL;
    if (require_main) {
        bool has_main = false;
        const char *ns = NULL;
        for (int i = 0; i < prog->decl_count && !has_main; i++) {
            Decl *d = prog->decls[i];
            if (d->kind == DECL_NAMESPACE) { ns = d->ns.name; continue; }
            has_main = !ns && d->kind == DECL_LET && strcmp(d->let.name, "main") == 0;
        }
        if (!has_main)
            diag_error((SrcLoc){0}, "no entry point: program must contain 'let main'");
    }

    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];
        if (d->kind == DECL_NAMESPACE) {
            current_ns = d->ns.name;
            continue;
        }
        /* `private` hides a top-level name from other namespaces. global::
         * is never imported, so there it would hide nothing. */
        if (!current_ns && d->is_private && d->kind != DECL_NAMESPACE &&
            d->kind != DECL_IMPORT) {
            diag_error(d->loc,
                "'private' at the top level hides a name from other "
                "namespaces, and global:: is never imported, so here it has "
                "no effect; remove it, or use it inside a module");
        }
        switch (d->kind) {
        case DECL_LET: {
            if (current_ns && strcmp(d->let.name, "main") == 0) {
                diag_error(d->loc,
                    "'main' is the entry point and must be declared in "
                    "global::, not in namespace '%s::'",
                    ns_display(intern, current_ns));
                break;
            }
            SymbolTable own;
            if (decl_binds_nothing(d)) {
                /* Declares nothing, so a second one is no redefinition. */
                detect_generic_func(intern->arena, d, NULL);
            } else if (symtab_lookup_ns(own_table(symtab, &own), d->let.name,
                                        current_ns)) {
                diag_error(d->loc, "redefinition of '%s'", d->let.name);
            } else {
                Symbol *let_sym = symtab_add(symtab, d->let.name, DECL_LET, d);
                let_sym->ns_prefix = current_ns;
                let_sym->is_private = d->is_private;
                detect_generic_func(intern->arena, d, let_sym);
            }
            /* Mangle non-main top-level names (functions and constants)
             * into the reserved `fc__` namespace, with the namespace's own
             * prefix, so none collides with a C keyword, a libc symbol at C
             * file scope (e.g. a global named `log`), or a same-named value
             * of another namespace. */
            if (strcmp(d->let.name, "main") != 0 && !d->let.codegen_name &&
                d->let.init) {
                d->let.codegen_name = decl_binds_nothing(d)
                    ? wildcard_c_name(intern, mangle_root(intern, current_ns))
                    : make_mangled(intern, mangle_root(intern, current_ns), d->let.name);
            }
            break;
        }
        case DECL_STRUCT:
        case DECL_UNION:
        case DECL_ENUM: {
            if (d->kind == DECL_STRUCT && d->struc.is_extern) {
                diag_error(d->loc, "extern %s must be inside a module with a 'from' clause",
                    d->struc.is_c_union ? "union" : "struct");
                break;
            }
            if (d->kind == DECL_ENUM) resolve_enum_values(d);
            if (d->kind == DECL_STRUCT) validate_struct_layout(d);
            const char *src_name = *type_decl_name(d);
            SymbolTable own;
            SymbolTable *here = own_table(symtab, &own);
            if (symtab_lookup_kind_ns(here, src_name, DECL_STRUCT, current_ns) ||
                symtab_lookup_kind_ns(here, src_name, DECL_UNION, current_ns) ||
                symtab_lookup_kind_ns(here, src_name, DECL_ENUM, current_ns)) {
                diag_error(d->loc, "redefinition of '%s'", src_name);
                break;
            }
            const char *qualified = current_ns
                ? intern_sprintf(intern, "%s::%s", ns_display(intern, current_ns), src_name)
                : src_name;
            register_type_decl(symtab, intern, d, mangle_root(intern, current_ns),
                               qualified, current_ns, d->is_private);
            break;
        }
        case DECL_MODULE:
        case DECL_IMPORT:
        case DECL_EXTERN:
        case DECL_NAMESPACE:
        case DECL_ERROR:
            break;
        }
    }
}

/* Module-level imports, in every module at every depth. */
static void resolve_all_module_imports(SymbolTable *symtab) {
    resolve_module_imports(symtab);
    /* Also process nested submodules within each top-level module */
    for (int i = 0; i < symtab->count; i++) {
        Symbol *ms = &symtab->symbols[i];
        if (ms->kind != DECL_MODULE || !ms->members) continue;
        resolve_nested_module_imports(ms->members, symtab);
    }
}

/* File-level imports, into each file's import table. */
static void resolve_file_imports(Program *prog, SymbolTable *symtab,
                                 FileImportScopes *file_scopes) {
    const char *current_ns = NULL;
    for (int i = 0; i < prog->decl_count; i++) {
        Decl *d = prog->decls[i];

        if (d->kind == DECL_NAMESPACE) {
            current_ns = d->ns.name;
            continue;
        }

        if (d->kind != DECL_IMPORT) continue;

        resolve_import(d, get_file_imports(file_scopes, d->loc.filename), symtab,
                       current_ns);
    }
}

/* The parser read `name<` as an instantiation only for names its pre-pass
 * found generic, from the same evidence pass1 reads (a type variable in a
 * struct or union body, or in a function's header). Check that every generic
 * pass1 found was among them; a miss would have parsed `f<T>(x)` as a
 * comparison. */
static void check_generic_names_seen(Program *prog, SymbolTable *tab) {
    for (int i = 0; i < tab->count; i++) {
        Symbol *s = &tab->symbols[i];
        if (s->members) check_generic_names_seen(prog, s->members);
        if (!s->is_generic || !s->decl || s->kind == DECL_MODULE) continue;
        const char *name = mangled_source_name(s->name);
        bool seen = false;
        for (int j = 0; j < prog->generic_name_count && !seen; j++)
            seen = strcmp(prog->generic_names[j], name) == 0;
        if (!seen)
            diag_fatal(s->decl->loc, "internal: '%s' is generic, but the parser's "
                       "generic-name pre-pass did not find it", name);
    }
}

void pass1_collect(Program *prog, SymbolTable *symtab, InternTable *intern,
                   FileImportScopes *file_scopes, bool require_main) {
    check_imports_first(prog);

    /* These read declaration names as written, so they run before mangling:
     * recursive type definitions that grow without end, types or modules
     * named after a built-in type, and members that share a name. */
    check_recursion_in_decls(prog->decls, prog->decl_count);
    check_builtin_type_name_decls(prog->decls, prog->decl_count);
    check_member_names_in_decls(prog->decls, prog->decl_count);

    register_modules(prog, symtab, intern);
    register_top_level_decls(prog, symtab, intern, require_main);

    /* Imports are lexically scoped: module-level imports are scoped to the
     * module (visible to children), file-level member imports go into per-file
     * tables. */
    resolve_all_module_imports(symtab);
    resolve_file_imports(prog, symtab, file_scopes);

    /* Every symbol is added, so pointers into the tables are stable: bind
     * top-level types to their defining symbols and members to their modules. */
    set_type_resolved_syms(symtab);
    set_module_parents(symtab, NULL);

    /* Infer const-vs-type kinds for generic parameters (whole-symtab fixpoint;
     * see infer_param_kinds above). Runs after all symbols and their
     * type_params/param_kinds arrays exist. */
    infer_param_kinds(symtab);
    check_generic_names_seen(prog, symtab);

    /* Assign deterministic codes to declared error constants (error groups).
     * Runs on the merged Program, so the numbering is whole-program. */
    assign_error_codes(prog, intern);

    /* Every declaration name is final: the emitted C names must be distinct. */
    check_c_name_collisions(prog);
}
