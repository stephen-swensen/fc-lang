# FC compiler architecture

This document describes how `fcc` is put together: the pipeline, what each
source file is responsible for, the invariants the code relies on, and the
design of the language server. It names functions only where they are the
entry point to a subsystem; for anything finer, read the code.

The language itself is defined by `spec/fc-spec.html`; `spec/examples.fc` is a
runnable tour of it. For building, testing and the contribution checklist, see
`CONTRIBUTING.md`.

## Overview

FC is a systems language that compiles to C11. `fcc` is a whole-program
compiler written in C11 with no dependencies beyond the C library: it reads
every source file of a program at once, type-checks them together, and writes
one C file that the user compiles with GCC or Clang. The emitted C is C11 plus
a few GNU extensions (statement expressions, `__attribute__`, `__builtin_*`),
listed in the spec under "Why C as a target"; the test suite compiles it with
gcc and clang under `-Wall -Werror`.

The same binary is also the language server (`fcc --lsp`), which runs the front
end in-process on every edit, and the interactive session (`fcc
--interactive`), which compiles and runs each input as it is entered.

## Pipeline

```
args -> lexer -> parser -> pass1 -> pass2 -> mono discovery -> mono finalize -> expand -> codegen
```

The command-line driver is `main()` in `src/main.c`:

1. **Arguments.** `args_expand` splices `@response` files into a flat token
   stream; `args_parse` interprets it (inputs, `-o`, `--flag`, `--len-repr`,
   `--backtraces`, host auto-detection of `os`/`arch`/`env` flags, and for
   `--native` `-c`, `-I`, `-l`, `-L` and the object, archive and library
   files to link).
2. **Lex** every input file. Conditional compilation (`#if`) is evaluated here,
   against the flag set, and each `#flag name` and `#embed "path"` in the
   active code becomes a string literal (the flag's value, the file's bytes).
3. **Parse** (`parse_files`, which also does steps 4 and 5). First it
   collects generic names across all token streams
   (`parser_collect_generic_names`): in expression position, `name<...>` is
   read as an instantiation only when `name` is a generic declaration, and any
   file may use a generic declared in any other, so this needs the whole
   program before parsing starts.
4. Each file is parsed into a `Program`. Syntax errors are reported and
   recovered from; if there are any, the driver stops after step 5.
5. The per-file programs are merged into one (`program_merge`).
6. **pass1** (`pass1_collect`): declarations, layouts, signatures, imports.
7. **pass2** (`pass2_check`): type checking. It runs even when pass1 reported
   errors, so name errors and type errors come out together. The driver stops
   if anything was reported.
8. **Monomorphization**: `mono_discover_transitive` finds every generic
   instance reachable from the ones pass2 registered, through function bodies
   and struct and union fields; `mono_finalize_types`
   resolves every instance's type names to their C names.
   Instance-level errors (a failed `static_assert`, a const-eval error, an
   infinite instance family) stop the driver.
9. **Expansion** (`expand_sequences`) puts the bodies of sequence functions into the
   loops that run them. It is an optimization only: `--backtraces` and
   `--native -g`, which show the program's own functions, go without it.
10. **codegen** (`codegen_emit`) writes the C file. With `--native`,
   `x86gen_emit` builds an object in memory instead, and `elf_link` links it
   into an executable (with `-c`, the object is written as it is).
11. If the program declares `error` groups, the driver writes the error-code
    map beside the C file (or the executable): the output path with
    `.errcodes` in place of its extension.

The language server runs steps 2-8 through `analyze()` in `src/analyze.c`,
step 8 only when pass2 reported nothing, as here; see
[Language server](#language-server).

## Source files

| File | Responsibility |
|------|----------------|
| `main.c` | CLI driver (above). |
| `args.c/h` | `@response` expansion and argument parsing, shared with the language server. Paths inside a response file resolve against that file's directory, and globs in it are expanded. |
| `token.c/h` | Token kinds and their display names (`token_kind_name`). |
| `lexer.c/h` | Tokenizer, the `#if` evaluator, the `#flag`/`#embed` resolver, and the layout pass that turns indentation into `INDENT`/`DEDENT`/`NEWLINE` tokens (the offside rule; a leading `\|` of a match arm is a same-level delimiter). |
| `ast.c/h` | AST node types (`Expr`, `Pattern`, `Decl`, `Program`) and the shared child visitors `expr_for_each_child`, `expr_any_child` and `pattern_for_each_child`. |
| `parser.c/h` | Pratt parser with error recovery. Produces the AST, including desugared forms (an `error` group becomes a module of constants). |
| `allocator.fc`, `builtin.c/h` | The part of the language written in FC: the `allocator` types, the functions an `alloc` or `free` with an allocator calls, and the `seq` struct. The build turns `allocator.fc` into bytes that `builtin.c` holds, and `parse_files` adds it to a program as a file named `<built-in>`, only when the program's tokens name `allocator`, `allocator_ops` or `heap`, or use a sequence (`yield`, `seq<`), so other programs' output is unchanged. The interactive session always adds it. |
| `types.c/h` | The `Type` representation, equality, printing (`type_name`), substitution, the context-free const-expression evaluator used by const generics, and type-name mangling (`instance_base_name` is the one rule for the template an instance is named from). Also the rules pass2 and codegen share about types: the constant operators (`const_binary_op`, `const_unary_op`, `const_cast_value`), what a type embeds by value (`type_byval_aggregate`), and which options are null-sentinel pointers (`option_inner_is_null_sentinel`). `str` and `cstr` are true aliases of `u8[]` and `u8*`: the `Type` keeps the alias spelling for messages only. |
| `pass1.c/h` | Symbol tables. Collects every top-level and module-level name, type layout and function signature so declarations can refer to each other in any order; resolves imports; assigns C names; numbers error codes; checks that no two declarations claim one C name. |
| `pass2.c/h` | The type checker: inference, name resolution, widening, casts, match exhaustiveness and reachability, provenance (escape) analysis, constant folding, generic validation, and registration of generic instances. `front_end_free` tears down what the front end built, for both fcc and the language server. |
| `facts.c/h` | Facts about expressions that pass2 judges by and codegen emits by, so the two agree: which operations `checked` and `unguarded` govern, which functions are static (`fn_static_target`: constants, and the only functions that cross to C), whether a pointer or integer is provably null/non-zero, whether an expression has a side effect, error-constant values, and how interpolated-string segments are sized. |
| `monomorph.c/h` | The instance table (`mono_register`), transitive discovery, and the finalize step that resolves instance type names. |
| `expand.c/h` | The expansion of sequences into loops: a loop over a call of a sequence function gets a copy of the function's body, with the loop's body where the function yields. |
| `backend.c/h` | What the two emitters share, so that they cannot disagree: types and names as the instance being emitted sees them (`conc`, `instance_type`, `enter_instance`), which types `==`, `hash` and ordering need a function for (`needs_eq_func`, `needs_cmp_func`), the C names of functions, lambdas and instances, the error-protocol wrappers of externs, pending defers (`DeferScope`), and the walk that collects a function's lambdas. |
| `codegen.c/h` | The C emitter. |
| `x86gen.c/h` | The native x86-64 emitter (`--native`): machine code for Linux, linked against the C library. See [Native backend](#native-backend). |
| `x86asm.c/h` | The native backend's assembler without text: the instruction encoder, code buffers with labels and relaxed branches, the layout of `.text`, and the object's `.eh_frame` and DWARF: the line table, and under `-g` the variables, scopes and types the emitter records. |
| `gdb_printers.py` | The gdb pretty-printers a `-g` program carries. The build turns it into `gdb_printers.h` (a byte array in the build directory) for `x86gen.c`. |
| `elfobj.c/h`, `elfbytes.h` | ELF64 relocatable objects in memory: sections, symbols and relocations, the writer, and the reader that merges an object the C compiler made (the header shim, and the linker's objects and archive members), resolving symbols as a linker does. `elfbytes.h` is the byte buffer and little-endian access it shares with the linker. |
| `elflink.c/h` | The native backend's linker: the object, the command line's objects, archives and shared libraries, then libm and libc, become a position-independent executable for glibc. See [Native backend](#native-backend). |
| `diag.c/h` | Error reporting. In server mode it reports to a sink and turns a fatal error into a `longjmp`. |
| `common.c/h` | The arena allocator; the `xmalloc`/`xcalloc`/`xrealloc` wrappers, which exit on out-of-memory; growable arrays (`DA_APPEND`); a string-keyed hash map (`HMap`); exact-size string builders; the intern table (the parser interns every name, so names compare by pointer); file reading; name helpers shared by several passes (`c_safe_ident`, `is_mangled_root_name`, `mangled_source_name`, `ns_display`); string-literal decoding and the one escape table (`simple_escape_byte`); the one format-spec reader and conversion table (`interp_spec_scan`, `interp_conv_class`), shared by the lexer, facts and codegen; and `g_len_repr`, the `--len-repr` setting. |
| `analyze.c/h` | The non-fatal front end used by the language server, for a program's files (`analyze`) and for a script (`analyze_script`). |
| `lsp.c/h`, `json.c/h` | The language server and its JSON-RPC value model. |
| `session.c/h` | The interactive session's front end: an input's items entered as units, and each unit checked against the ones before it. The session and the language server's script analysis both run it. |
| `repl.c/h` | The interactive session (`--interactive`): each input's items compiled one by one against the session so far, linked in memory, and run in a process that keeps the running program. See [Interactive session](#interactive-session). |
| `lineedit.c/h` | The session's line editor: raw-mode editing, history, bracketed paste. |
| `builtin_docs.inc` | Hover documentation for built-in intrinsics (user-facing markdown). |
| `platform.c/h` | Host detection (`os`/`arch`/`env` flags) and path canonicalization. |
| `version.c/h` | `--version` output; the build writes the git and compiler details into a generated header. |

## Front end

### Lexer

The lexer scans the source, then runs a layout pass that converts indentation
into block tokens. A `#!` first line is skipped as a comment, so a script can
be run as a program. Tabs are a compile error. Every lexical error (a tab, an
unterminated string or comment, inconsistent indentation, a bad `#if`) is
fatal: it calls `diag_fatal`, which exits in the CLI and aborts the analysis
in the server. The only other fatal errors are I/O failures in the driver,
running out of memory, and internal errors: a node reaching a pass in a shape
an earlier pass should have ruled out.

The layout pass keeps a stack of open blocks and one of open brackets, each
bracket with the number of blocks open where it stands. When that is all the
blocks there are, layout is suspended: a line break emits nothing unless the
line ended with a block-former and the next is further right than the
enclosing block. A block opened that way is closed by its bracket's close, by
a comma of the bracket's own, or by a line to its left. The commas that are not
the bracket's are those between a `for` and its `in` and those in a
type-argument list. The lexer cannot know which names are generic, so there it
takes `name<...>` for one only when the `<` touches the name.

After the `#if` filter, `resolve_hash_forms` replaces `#flag name` and
`#embed "path"` with a string literal token. Its `start`/`length` still cover
the form's source text (so the parser's slices of source between tokens stay
in one buffer), and `Token.lit` holds the literal's body: the value or file
bytes written as FC literal text (printable ASCII as itself, `\`, `"` and
`%` escaped, other bytes as `\xNN`), interned, so the AST's literal points at
it for the life of the analysis. The parser reads a string token's body
through `str_tok_body`. Every later pass sees an ordinary string literal. An
unset flag or unreadable file is a `diag_error`, not a fatal error: the form
becomes an empty literal and checking goes on. Because the literal text lives
in the analysis and an embedded file can change while its source does not,
the language server's lex cache never keeps a file that uses either form.

### Parser

The parser is a Pratt parser for expressions plus recursive descent for
statements, patterns and declarations. It never aborts:

- `expect` reports a mismatch and returns without consuming, so the caller
  keeps going with what it has.
- An unparseable region becomes an `EXPR_ERROR`, `PAT_ERROR` or `DECL_ERROR`
  node. These exist only when an error has been reported, so they never reach
  codegen.
- Progress is guaranteed by the leaf rule (the prefix and pattern-atom
  parsers consume the offending token unless it is a hard stop) and by a
  progress check in every item loop. The top-level and module-body loops also
  resynchronize at the next declaration (`recover_to_decl`); `DECL_PARSERS`
  is the one table of declaration-starting keywords.
- Where the parser tries one reading and may back out (a parenthesized type
  that might be a cast, a `<` that might open type arguments), the attempt runs
  inside `diag_speculate_begin`/`diag_speculate_end`: its errors are held and
  dropped if the parser backtracks, so an abandoned reading reports nothing.
  Held errors are not in `diag_error_count()`, so code inside a speculation
  that compares error counts sees none of them.

### pass1: declarations

pass1 walks declarations only. It builds the global `SymbolTable` and one
member table per module, records struct/union/enum layouts and function
signatures, and resolves `import` statements into import tables (one per
module body, one per file). Imports must precede other declarations in a file
or module body.

Name resolution, which pass1 sets up and pass2 carries out, looks in this
order: local scopes, then for the current module its members and then its
imports, then the same for each enclosing module in turn, then the importing
file's file-level imports, then global declarations. File-level imports are
visible only to the file that wrote them. `resolve_name` in pass2 is the one
implementation of this order. The two halves of a type/module pair are each
found by it, filtered to their kind (`companion_of`), so a type and a module
of one name pair at whatever levels they were declared or imported; and
`check_companion_clashes` judges each pair, with that same lookup, at the
level where it forms, reporting a name that both halves define.

### pass2: type checking

Types flow bottom-up: every binding's type comes from its initializer, and
function parameter types anchor inference. There is no global unification.
pass2 walks each function body with a scope chain and annotates the AST in
place: each expression gets its `Type`, each identifier the `Symbol` it
resolved to, and each binding a function-local C name.

An expression that fails to type-check gets `TYPE_ERROR`, which is accepted
silently everywhere, so one mistake produces one diagnostic rather than a
cascade.

A call needs the called function's return type, which only checking its body
gives, so pass2 checks a function when a use reaches it first. A function that
leads back to itself is the case where that does not work. Before any body is
checked, `find_rec_groups` finds those: the strongly connected components of
the graph of which let names which. When the walk or a use reaches a member,
`infer_group` finds the return types of all of them. It checks copies of the
bodies (`expr_clone`) with `CheckCtx.inferring` set, in which a call of unknown
type is `TYPE_UNRESOLVED`, anything computed from one is `TYPE_ERROR` unless
its type is the same regardless (`type_despite_unknown`), errors are muted
(`diag_mute`), and no instance is registered. A body with a result of known
type settles its function, and the rounds go on until one settles nothing.
Then each member is checked once in the ordinary way, with every type known,
so the inference leaves nothing behind but the types. A local function is a
group of one (`infer_local`).

**Sequences** are rewritten by pass2 as it checks them ("Sequences" in
`pass2.c`), so no backend knows of `yield`, `yield_all` or a `for` over a
sequence. A sequence function becomes one that takes a consumer,
`(elem) -> bool`, as a last parameter and returns whether it ran to its end;
a loop's body becomes a lambda (`func.for_body`) passed as that consumer; and
`return`, `break` and `x?` in it become an assignment to variables around the
loop and a `return false`. What follows from that:

- The type `(A) -> seq<T>` is that of the function emitted, from the parser on: a
  `TYPE_FUNC` with the consumer as its last parameter, a `bool` result and
  `func.is_seq` set (`type_seq_func`). So a sequence function is an ordinary
  function value to everything after pass2. Only what speaks of the type as written
  asks for the flag: `type_name`, `type_written_params`, and in pass2 `fn_result`,
  the type of a call. The flag makes it a type apart, which `'b` in `('a) -> 'b`
  does not unify with, since a call of `f` there would return a `seq`.
- The consumer's type needs the element type before the body is checked, so
  `infer_seq_elem` checks a copy of the body first, as `infer_group` does.
- A rewritten node is made with its type and marked `Expr.checked`, so that
  `check_expr` does not go over it again. Names the rewriting makes up begin
  with a space, which no source name can, and the language server hides them.
- The enclosing function's return type is not known where the rewritten
  `return` needs it. The code refers to one `Type` cell for each function,
  `LambdaCtx.exit_type`, which `settle_seq_exits` fills in at its end.
- A `for` or `yield_all` directly over a call passes the consumer to it; only
  a sequence used as a value makes a `seq` struct (`make_seq`).

`expand.c` then undoes the calls it can. A call whose consumer is a known lambda
becomes a block that binds the arguments and holds a copy of the function's body,
and a call of the consumer there becomes a copy of the loop's body. It works on
the checked tree, after monomorphization, so a copy of a generic's body has its
types substituted and every copy gets its own names. A `return` in what was
copied becomes a break with a label, out of an `EXPR_LOOP` with that label, which
runs once: a `goto` in C. What a `let` or parameter is bound to is known when it
is a lambda, a `seq` literal or the name of a sequence function, so
`seq.take(seq.map(...))` and `seq.flat_map(s, f)` expand all the way down. An ordinary function given a known sequence, such as `seq.fold_left`, is
expanded too, and what a `let` of a sequence binds is moved out to the statements
around it (`lift_list`) so that loops over it see it. Recursive functions and
larger bodies given to several yields stay calls. A copy that uses `alloca` is a
labelled block, which gives the memory back when it is left, as the call would
have. gcc does not see through a sequence over a sequence by itself, and the
native backend inlines nothing.

Besides typing, pass2 does:

- **Widening and casts.** Implicit widening only where lossless; everything
  else needs a cast. Every implicit widen in concrete code goes through
  `wrap_widen`, which is also where an integer quotient widening to a float
  is refused (generic instances check call arguments in
  `check_generic_call_args`). It also turns a static function into a C
  function pointer (`TYPE_C_FUNC`, the type `extern (A) -> R`), as an implicit
  cast, so a backend meets the conversion in one form: a cast whose operand
  `fn_static_target` resolves.
- **Exhaustiveness and reachability** of `match`, with a Maranget-style
  pattern matrix: `find_witness` names a missing case, and
  `mark_reached_rows` partitions the values in one pass to find which rows
  any value selects, rejecting an arm, or an or-pattern alternative at any
  depth, that none does. Flattening an arm's or-patterns records which
  alternatives each row was built from, so an alternative is unreachable
  when no reached row used it. An arm keeps its rows as `MatchArm.tries` when
  it has a guard and one value may match several of them; the backends then
  emit the guard once per row.
- **Provenance.** Pointer and slice expressions carry where they point
  (stack, heap, static, unknown), which rejects returning a pointer to the
  stack, freeing non-heap memory, and storing stack pointers in heap objects.
  Stack provenance also records a loop level: `PROV_STACK + n` is storage a
  loop body makes (a slice literal, an interpolated string, a closure
  context, an `alloca`, the address of a body variable), reused by every iteration of the
  function's n-th enclosing loop, since codegen gives each such site one
  function-level slot, or gives the memory back (an `alloca`). Storing it in a
  variable declared at a lower level, or leaving the loop with it as the `break`
  value (`break_keeps_iteration`), is rejected. Always test with `prov_is_stack`, never `== PROV_STACK`.
  `PROV_ENCLOSING + n` is the stack of a function around a closure, which outlives
  the closure's call; the larger n, the deeper the function or loop it belongs to.
- **Code that runs again.** Tags do not follow the order of statements, and what one
  iteration stores in a variable the next one reads. So when checking a loop's body
  gives a variable from outside it a tag it did not have, `check_loop_body` puts a
  fresh copy of the body (`expr_clone`, made before the check) in its place and checks
  that, until a check changes no tag. What a closure does is judged again in the same
  way, where it is made and where a function may call it many times (`Rerun`). Anything
  a check of a body records outside the body has to bear being recorded twice, or be
  taken back there (`forget_exits`).
- An element that points into its sequence's frame lasts one iteration of the
  loop over it. A sequence function notes that it yields such
  (`func.yields`, stack at `PROV_FRESH_LEVEL`), and a `seq` value carries it as
  its `elem_prov`; the loop gives its variable the level of its body.
- **What a call does with what a function is given.** A function is given its
  arguments and, a closure, the variables it captured. Inside it, what those
  point into is `PROV_GIVEN` with a set of bits (`GivenSet`): for each parameter,
  one for what it points into and one for what is reached through that; for each
  captured variable, the same for its value and for the variable itself, seen as
  a pointer. A set also keeps what is known of the memory where the closure is
  made (`known`), so a captured stack value is still a stack value inside.
  Checking the body gathers, in `func.flow`, the sets its result carries and each
  store of them, with where it goes (`FlowStore`). `check_call_flow` puts in the
  provenance of the arguments and of the captured variables, gives the result its
  own, and judges each store as an assignment made at the call. A closure that is
  called where the compiler does not follow it is judged for its captures where
  it is made (`check_made_closure`).
  Every store, written or made by a call, goes through one test: `outlives`
  compares the value with its destination and `check_store` reports.
  A named callee is always checked before a call of it is judged, except a
  recursive one, which says nothing, so the order of declarations never shows.
  Stack memory stored in memory from before the call is an error unless the
  address is written there (`is_lent_address`), which sets `func.lends_frame`
  (`lend_frame`). The address of a captured `let` does not count as written: it is
  that of the closure's copy.
  A function that was given, as an argument or by capture, is followed through its
  calls: `func.flow` records what each is given (`Applied`), and two more bits stand
  for what it returned. At the call, if it is a lambda or names a function, that
  function's own flow says what becomes of those (`prov_returned_by`,
  `check_applied`); any other function value says nothing.
  A new kind of expression that passes a value on must pass on both tags.
- **Visibility.** `member_visible` is the one test of whether a private
  module member can be named from the code being checked. `m.x` in an
  expression is judged by `check_module_member`, and every other written name
  (a type, a constant argument, a literal's head) by `reject_hidden_name`,
  each step of the path included. `check_exposed_types` runs once every type
  is inferred and rejects a declaration whose type uses something more
  private than itself. Imports are judged in pass1.
- **The `let` rule.** A `let` is read-only through its own storage: a write
  whose path stays inside a binding's bytes (fields, tuple and inline-array
  elements) needs `let mut`, `&` of such a path is const, and a view of an
  inline array on it is a const slice. One walker, `readonly_storage_root`,
  finds that binding for all three, at every scope: a local, a session
  binding, or a constant named bare or qualified. Keep it the only
  one; a second copy for module constants once drifted from it.
- **`const` covers one reference.** Reading a field, element or pointee
  gives its declared type; nothing is re-qualified on the way out. A write is
  refused when its path crosses a const pointer or slice before leaving that
  reference's memory (`is_write_through_const_type`), which is also what makes
  a view of an inline array const. Const is added inside a reference only
  behind a const one (`elem_gains_const` in types.c).
- **Constants.** Every `let` outside a function, at the top level or in a
  module, is a constant (`decl_is_static`; the one exception is a session
  binding): `check_static_let` folds its initializer, which must be a
  constant expression, and both backends emit it as static data, so no
  initializer runs before `main`. The predicate is the line between the two
  kinds of global; `is_module_member` only says where a `let` was declared.
- **Constant backings.** Folding a constant clones the folded
  trees of the constants it names; a cloned slice literal points at the
  original through `array_lit.backing_of`, so both backends emit one backing
  and every constant naming a table aliases it. A backing is placed in
  read-only data only when the literal's head is `const`
  (`array_lit.is_const`).
- **`const` literals in functions.** `check_const_array_lit` requires constant
  elements and folds them in place, so the literal is static data of the
  function: a block-scope `static const` array in C, a label of its own in the
  native backend, one for each instance of a generic. Elements only the C
  compiler knows (an extern constant) are stored at the literal instead by the
  native backend.
- **Captures.** A closure copies the `let`s it uses into its context. A
  `let mut` is captured by reference: `check_ident` rewrites each use inside
  the closure to `*ref`, where `ref` is a context field of type `T*` filled
  with the variable's address by the creating function (`take_address`) or
  copied from an enclosing closure's own context. Both backends see an
  ordinary pointer capture; the LSP shows the pointee type
  (`is_by_ref_capture`).
- **Constant folding** for top-level initializers and const-generic arguments.
- **Type declarations, before any body.** Every struct's and union's field
  and payload types are canonicalized: stub names become mangled names and
  constant generic arguments are folded. Then each generic instance a field
  type names is judged as the same type written as a parameter's would be
  (argument count and kinds, where `void` stands, sizes) and, when concrete, registered,
  since the struct holding it may be all that names it. The field keeps its
  stub (see [Walkers](#walkers)). An extern's type is resolved at the same
  point, in its module's scope (`resolve_extern_type`), and a type C does not
  have is rejected there (`type_not_in_c`), as it is in an extern struct's
  fields. A type that fails is poisoned, so the uses of the field or extern
  don't report it again.
- **Default arguments.** `check_param_defaults` checks a function's defaults
  before its body, in the scope the function is declared in, and keeps what a
  call copies on the `Param` (`default_arg`). `complete_args` adds a copy
  of each argument a call leaves out (`const_clone_expr` with an `ArgCopy`,
  which substitutes the call's type arguments), so every later pass sees a call
  with all its arguments, in the order of the parameters. Named arguments
  (checked by `check_arg_names`) may be written in another order, which
  `call.eval_order` records: whatever depends on when an argument runs goes
  through `call_eval_arg`, as the child visitors and both backends do.
  `call.default_count` says how many the source does not have. A lambda in a
  default that uses type variables becomes a generic function with no name of
  its own (`make_default_fns`, `func.default_fn`), and the copy holds an
  `EXPR_FN_INST`, the instance for the call's types (`default_fn_inst`). So it
  is checked and emitted like any instance, and only where a call uses it.
  `name<Types>` becomes one too (`check_fn_inst`): the parser marks it as a call
  with `bare_inst`. The function a call names is `named_fn`: a function's type, and so
  a function value, has no defaults.
- **Generics.** A generic body is checked once, with type variables abstract.
  Each instantiation is registered with the mono table, and the checks that
  depend on the concrete types (operator operands, sizes, const arguments, where
  a type argument of `void` stands) are
  made per instance by `validate_generic_expr`, which walks the body under
  that instance's bindings and reports through the chain of instantiations
  that led to it (see [Invariants](#invariants)). The instances form one
  graph for all of pass2 (`GenGraph`): a body is walked once, recording the
  generic calls it makes, and each call with concrete arguments in checked
  code starts a run that walks the graph breadth-first from its instance, to
  the depth monomorphization allows (`MONO_MAX_CHAIN_DEPTH`). A run walks a
  body again only if it failed, so every call that leads to a failure reports
  it with its own chain, and it stops at instances an earlier run found
  clean. An instance no run reached within the depth is past it from every
  call, the chain monomorphization would reject, and pass2 reports it in the
  same words (`report_endless_chains`), as it does the instance limit
  (`MONO_MAX_INSTANCES`), so the editor sees both. An instance's size check also covers the
  instances its fields name (`d: cbox<'n - 3>` in `s<3>`) a few steps on;
  monomorphization checks the sizes of every instance it makes, however far
  its chain runs.

### Monomorphization

`mono_register` is the single place a generic instance enters the table. It
mangles the instance name, evaluates the instance's `static_assert`s, and
rejects a chain of instantiations that never comes round. `mono_find` looks
an instance up by its interned mangled name through a hash index. Each instance
records the instance whose body or fields first named it (`named_by`; an
instance pass2 registers has none) and how many such steps separate it from
the nearest one pass2 registers (`depth`): discovery walks the instances in
the order they were registered, a function's body or a struct's or union's
fields alike, so it is breadth-first from all of those at once. A generic may instantiate itself with any
arguments, and a family whose values come round again (`f<'n / 2>` reaches
`f<0>`) closes by itself; one that is still making new instances past
`MONO_MAX_CHAIN_DEPTH` (1024) steps (`f<'n + 1>`) is rejected, naming the
first two instances of its template on the chain. A type argument that grows
is reported sooner by the cap on its nesting depth, and pass1 rejects a type
that wraps its own parameter in a self-reference at its definition. Once any
error has been reported it registers nothing, so in a
program (or an editor buffer) that already has an error, no further instance
is checked. After pass2, discovery walks every instance once, and finalize
resolves every type name to its mangled C name. Codegen's
`emit_types` sorts every struct and union definition, instances and
top-level declarations together, so a by-value field's type is defined before
the struct that holds it.

### Code generation

`codegen_emit` writes, in order: the preamble (includes and defines), runtime
support helpers (`emit_runtime_support`), type definitions, prototypes,
globals, function bodies, and the backtrace table when `--backtraces` is on.
Generic functions and types are emitted once per instance, with a
substitution context that maps type variables to the instance's concrete
types: `subst_resolve` gives a node's type in the current instance, and
`instance_type` also resolves a generic stub to the instance's struct. The
body is written first, into the output file itself; the headers the preamble
includes and the runtime helpers it defines are then chosen by what the body
uses (`scan_body_needs`), and the file is rewritten as preamble, runtime
support, body. No emitter reports what it needs.

### Native backend

`fcc --native` replaces `codegen_emit` with `x86gen_emit`, which builds an
ELF relocatable object of x86-64 machine code (System V ABI,
position-independent) for a fast development build, and `elf_link` links it
into an executable: no C compilation, no assembler and no linker. With `-c`
the object is written instead, for `cc out.o -o prog`. It walks the same typed,
monomorphized AST as the C emitter and must mean exactly what the emitted C
means; `make test-native` runs the suite through it. It does no data-flow
analysis; across a function it only keeps locals in registers. Before a
function is emitted, one walk over its body numbers the nodes in source order
and finds each local's live range: from its binding to its last use,
stretched to the end of a loop that uses it but binds it outside, to the end
of the function when a defer reads it, and over the few reads the emitter
makes later than their place in the source (an argument read at the call, a
container indexed after its index, an assignment's target found after its
value). Integer locals whose address is never taken then share the
callee-saved registers, most used first (a use in a loop counts eight times
one outside), where a register's uses outweigh saving it; float locals take
`%xmm8`-`%xmm15` where no call falls in their range, since no register keeps
a float across a call. A register local has no address: the walk keeps a
local whose address is taken in its frame slot, and an emitter change that
reads a local out of source order must stretch its range in the walk.

Within an expression it takes the short forms a C compiler takes at `-O0`.
An operand that needs no code of its own, a constant or a place at a fixed
address (a local, a global, a field or tuple element of one, a slice's `len`
there, the same through a pointer in a register, an integer widened from
one), is read by the instruction that uses it, or loaded after its sibling
without a spill, and a store to such a place goes straight to it. A value
kept while its sibling is evaluated stays in a scratch register when the
sibling makes no call. A commutative operator (`+`, `*`, `&`, `|`, `^`)
reads a kept left operand from where it was kept, and a constant or
fixed-place one in place once the right is computed (a fixed place only when
the right makes no call, which could change it). A constant argument, or a
local one no later argument can change, is loaded into its register at the
call, and the last argument computed stays where it was computed. A struct's
fixed-array field is indexed in place against its constant length, a slice
field reached through a pointer kept in memory is found with one load after
the index, and an element is loaded, and stored when neither index nor value
makes a call, through an indexed address. A comparison that decides a branch
sets the flags the branch tests, and `&&`, `||` and `!` there become jumps.
Division by a constant skips the checks that cannot fail, and a power of two
becomes shifts; a float divided by a power of two whose reciprocal is a
normal number is multiplied by that reciprocal, which gives the same result.
An integer constant converted to float exactly is a float constant. No jump
is emitted where control cannot arrive or would fall through to its target
anyway. So its code runs at about twice the speed of `gcc -O0` and half that
of `gcc -O1`, and a call in tail position is a jump whenever the callee
cannot see the caller's frame (no pending defer, no address of a local,
stack slice literal, interpolation buffer, `alloca` or capturing closure in
the function, all arguments in registers).

A tail call a function makes of itself is a jump in both backends, with no such
conditions. pass2 decides it, from the provenance of the arguments and
`func.lends_frame` (`mark_self_tail`), and sets `call.is_self_tail`. A backend gives the
parameters the arguments, once all are evaluated, and jumps to the start of the
body: `goto _fc_again` in C, `gen_self_tail` in the native backend. A generic
function's call is one only when it names the instance being emitted, which is
known there. Since the body may then run many times in one frame, codegen gives
every `alloca` in it a slot, and the native backend puts `%rsp` back.

The emitter and the register walk recurse with the expression tree, and use
more stack for each level than the front end does. They check the stack as it
does (see [Walkers](#walkers)) but report an ordinary error, after which every walk
returns at once. At the default 8 MB stack that is about a thousand levels.

The backend is built only on Linux x86-64, since its objects are ELF, its
calls name the Linux C library's symbols (`stderr`, `__errno_location`) and it
runs the C compiler through `/bin/sh`. On any other host `x86gen.c` and
`elflink.c` compile to stubs that report `--native` as unsupported, and the
rest of fcc builds and works as usual.

The emitter calls the encoder in `x86asm.c` once per instruction, through
macros named after the AT&T mnemonics with the operands in AT&T order
(`movq(R(RAX), fp(off))` is `movq %rax, off(%rbp)`). Each instruction is
encoded the way GNU as encodes the same line, branches included: a branch
takes the two-byte form when its target is in reach, decided once the whole
text is laid out. So the object is the one `as` would make of the equivalent
assembly, and `objdump -d out.o` shows the code; `make test-native` checks
the encoding against `as` itself (`tests/x86asm_test.c`, every form the
encoder offers, over the registers and addressing modes that encode
differently). Calls and jumps to functions
in the object, and references to labels in `.text`, are resolved in place;
everything else (data, the C library, the GOT) becomes a relocation, as `as`
would make it. The object carries `.eh_frame` for the standard frame and a
DWARF line table, so debuggers step FC source and unwind through FC frames.

Under `-g` the object also describes the program's variables and types
(`dbg_*` in `x86asm.h`), and the code changes in two ways that keep every
local where the description says it is: no local is given a register
(`assign_registers` assigns none), and a failure path is emitted in line,
jumped over, instead of in the function's cold tail, so it lies within the
scopes of the code around it. Each binding (`let`, a pattern's, a `for`
variable) opens a lexical block at the code after its store, which ends with
the block it was bound in (`gen_stmts`, a match arm, a `for` body), so blocks
nest as bindings do and a shadowing binding is the innermost; a variable's
location is its frame slot, from the frame base, the CFA. Types are described
as the backend lays them out (`dbg_type_of`, memoized by a key of their
layout), each named as FC spells it, behind a typedef of the same name, so
gdb shows `point` rather than `struct point`. Rows of the line table change
too: a function's prologue is a row of its definition's line that is not a
statement, its body's first row is marked as where the prologue ends, and
code with no FC source (the C entry, wrappers, helpers) ends the row
sequence, so a debugger stepping in goes past the prologue, through a tail
call too, and steps over the rest. gdb would ignore a row of line 0 inside a
sequence. The object carries `gdb_printers.py` in `.debug_gdb_scripts`,
which shows values by those names. Without `-g` the object is what it was,
byte for byte. `make test-debug` runs programs under gdb
(`tests/run_debug_tests.sh`).

Values: an integer, bool, enum, pointer or null-sentinel option is in `%rax`,
sign- or zero-extended to 64 bits by its type; a float is in `%xmm0`; every
aggregate is in memory and `%rax` holds its address. Every binding and
temporary has a fixed `%rbp`-relative slot, and nothing is pushed, so `%rsp`
stays 16-byte aligned throughout a body. Layouts follow the C rules, so FC
types and C types agree at the boundary; FC functions use the System V
calling convention, with the context pointer as a trailing argument. A
`T!` stays one argument here, unlike in emitted C.

What only a C header knows comes from a probe: a small C program, compiled
and run once, prints each extern constant the program uses and the layout of
each extern struct field it uses (a bit field, or a member wider or narrower
than its FC type, is read and written with conversion). The C compiler
searches the sources' directories for the headers, then the `-I`
directories, then its own (`CPATH`, `C_INCLUDE_PATH`, the system's).
Functions defined in a header beside the sources, and constants that are C
function pointers, whose addresses only the link settles, are compiled by the
C compiler into a shim object of function pointers, which is merged into the
output; a header found any other way is a library's, whose functions the
link supplies. Both are cached in `$XDG_CACHE_HOME/fcc` (`~/.cache/fcc`),
keyed by the C compiler, the include path (`-I`, `CPATH` and
`C_INCLUDE_PATH` included) and the C source. Each entry lists every file the
compiler read (from `-MD`), with its size and times, and every place where a
new file would shadow one of them: its name in each directory the compiler
searched before the one it came from, and each directory it skipped for not
existing (the search order from `-Wp,-v`). An entry is used only while every
file is unchanged and every place still empty, so the C compiler runs again
when the declarations change, a header changes, or a header appears that the
search would find first. A result is not cached when a file it read changed
in the second or two before the compile, since the compiler may have seen it
mid-edit. Entries are written to a temporary file and renamed into place, so
parallel builds never read a partial one.

Under `--len-repr 16` or `32` a slice header is still 16 bytes, as in the C
build, since the pointer's alignment pads a narrow len. The backend reads the
len at its stored width and stores all 8 bytes of it, which is safe because
every stored len is in range. The runtime capacity checks are the C build's,
with the same messages.

With `--backtraces`, every function the backend emits gets an entry in a
table of code ranges, names and definition sites. Before it aborts, each
failure path calls a helper that walks the stack with the C library's
`backtrace()`, which unwinds through the backend's `.eh_frame`, and prints
the frames as the C backend does. A frame outside every range, such as the C
library's under a callback, is printed as `backtrace_symbols()` names it. Since
tail calls are jumps, a trace has the frames a C build at `-O2` has.

The linker (`elflink.c`) makes what `cc -pie -z now -z relro` makes of the
same object, for glibc, with an entry point of its own (`_start`, which calls
`__libc_start_main`) in place of the C compiler's startup files. Objects named
on the command line merge into the backend's object through `obj_merge`, as
the shim does. Archive members merge in while one defines a symbol still
undefined, whatever the archives' order. What remains comes from the shared
libraries (`-l` and named files, then libm and libc), the first in
command-line order that defines it at its default version; a library becomes
a `DT_NEEDED` entry only if a symbol came from it. Libraries are looked up in
the `-L` directories, `LIBRARY_PATH`, then GNU ld's system directories, and a
`.so` that is a GNU ld script (libc.so is one) is read for its `GROUP`,
`INPUT` and `AS_NEEDED` lists. Everything binds at startup: an imported
function's PLT stub jumps through its GOT slot, which a `GLOB_DAT` relocation
fills. A GOT load of a symbol defined in the executable becomes a `lea`, as
GNU ld relaxes it, and an imported variable addressed directly (as gcc's
`-fPIE` code does) is copied into `.bss` with an `R_X86_64_COPY` relocation and
exported under every name the library has for it. The layout is GNU ld's four
segments with file offsets equal to addresses, each segment on its own page:
headers and the dynamic linking tables; `.plt` and `.text`; `.rodata`,
`.eh_frame_hdr` and `.eh_frame`; then `.data.rel.ro`, `.dynamic` and `.got`
(read-only after relocation) and `.data` and `.bss`. The executable keeps the
object's symbols and DWARF, so debuggers and profilers see what they see in
the `cc`-linked one. What the linker does not support (thread-local storage,
IFUNC symbols, LTO objects, the large code model, code compiled without
`-fPIC` or `-fPIE`, thin archives, other linker script commands) is an error
naming the input, and such a program is built with `-c` and linked by `cc`.
`make test-native` also runs `tests/run_link_tests.sh`, which links C objects
and archives both ways and checks the errors; `make test-native-cc` runs the
suite with `cc` linking the backend's objects, the check on the linker.

## Invariants

These are the rules the code depends on. Breaking one tends to produce C that
compiles and does the wrong thing, so they are worth knowing before changing
anything nearby.

### Errors

- There is one diagnostic severity: error. There are no warnings and no
  advisory passes; a check is important enough to fail the build or it is not
  made.
- Codegen never runs after an error. pass2 does run after recoverable parse
  and pass1 errors in the language server, and after pass1 errors in the CLI.
- Codegen reports a form it cannot emit with `internal_error`, which is an
  ordinary error: the driver checks the count after codegen and deletes the C
  file (and its `.errcodes` map), so a compiler bug never leaves broken output
  behind.
- Any error channel that stashes an error to report later must be drained by
  a caller that owns a diagnostic site. The main one is the const evaluator
  (`const_type_eval` in `types.c`), which runs inside type substitution with no
  diagnostic context and stashes its first failure; `const_eval_take_error`
  reports it and `const_eval_error_pending` asks whether one is waiting. The
  worst failure is `fcc` exiting 0 with broken output.

### Single resolution

Each name is resolved once, in pass2, and the result is stored on the AST
(`EXPR_IDENT.resolved_sym` and `companion_module`, `EXPR_FIELD.resolved_member`
and `companion_module`, and the call's resolved callee). Later code reads the
stored result, through `expr_symbol` and `expr_module` in pass2, instead of
looking the name up again. Resolving twice in different contexts is how a
parameter that shares a name with a module ends up meaning the module.

After pass2 every type name carried by a `Type` is canonical: the key it has
in the global symbol table. Mono and codegen look types up there by that key,
which is a table read, not a second resolution through scopes.

### C name spaces

FC identifiers cannot contain `__`. That keeps three name spaces in the
emitted C apart:

- `fc__...` for user declarations: `fc__` plus the FC path joined by `__`
  (`fc__name`, `fc__mod__name`, `fc__ns__mod__name`). Rooting the whole path
  keeps a module named `fc` from colliding with the prefix. The scheme is not
  injective (namespaces and nested modules flatten onto one separator), so
  pass1 reports any second declaration that claims an emitted name. Extern C
  names are emitted as written, so the parser rejects one that starts with
  `fc__`.
- `fc_<kind>_...` for names the compiler derives: `fc_str`, `fc_main`,
  `fc_eq_*`, `fc_cmp_*`, `fc_hashof_*`, `fc_fn_*`, `fc_tag_*` (a union's tag enum), `fc_tv_*` (its
  enumerators), `fc_slice_*`, `fc_option_*`, `fc_result_*`. The kind prefix
  is what keeps these apart from user names, and every join of two names must
  be shown injective: an FC identifier can start or end with `_`, so `a__b`
  can split two ways. (That is why tag enumerators put the variant first.) A
  suffix is added only after a prefixed name, where it stays inside that
  kind's space (`fc_enum_of_<E>_i`). A name derived from a type must
  distinguish exactly what the emitted C type distinguishes; `type_ident_eq`
  in codegen is that relation.
- `_l_<name>_<id>` for every function-local binding (let, parameter, loop
  variable, pattern binding), assigned by `local_c_name` in pass2, plus
  `_<temp><n>` for codegen temporaries. Compiler-made helpers share the `_`
  prefix: a lifted lambda `_fn_<n>` (suffixed `__<instance>` inside a
  generic instance) and its context struct `_ctx_<lambda>`, a function-entry
  backing slot `_fc_back_<n>` (for a slice literal, an interpolation buffer
  or a closure's context), and a constant's backing array
  `_fc_const_backing_<n>`. Source names never reach C directly, so a local
  can be named after a libc function or a C keyword.

Struct fields and union payloads keep their FC names (escaped by
`c_safe_ident` if they are C keywords); they live in per-type name spaces.

### No fixed buffers for names

Text that embeds an identifier, a qualified name, a type spelling, a
diagnostic, or a path is sized to its content, using `str_sprintf`,
`arena_sprintf`, `str_appendf` or `intern_sprintf` from `common.h`. A
truncated name is not an error; it is a different valid name (a member path
cut to a shorter member, two namespaces merged onto one symbol, a number
missing digits), and it fails silently. A fixed buffer is fine only for
content bounded by construction, such as an integer rendering or a
compiler-generated counter name.

`type_name()` returns a string from a small ring of rotating slots. Copy it if
you need to hold more than a couple at once.

### Slice lengths (`--len-repr`)

`.len` is an `i64` in the language on every target. `--len-repr 16|32|64`
changes only how wide the stored length is (`fc_len_t`) and the width of
bounds-check comparisons. Soundness rests on one rule: every stored length is
proven to lie in `[0, FC_LEN_MAX]` when the slice is constructed, either
statically in pass2 (literals, fixed arrays, const-generic sizes) or by a
runtime check in the emitted code (raw parts, `alloca`, `cstr` to `str`,
`argv`, `str` interpolation; a `cstr` has no stored length). An `alloc` of
more elements than fit returns `none`. Any new way to construct a slice must
go through this rule, in both backends, and `make test-gcc-len16` and
`make test-native-len16` must stay green.

### Generic instances mean what concrete code means

An instance of a generic function or type behaves exactly as the same code
written with the concrete types would: the same result types, the same
widening, the same checks. A generic body may not type an operation
differently from its concrete counterpart, and a check the generic body
cannot make is made per instance by the concrete rule.

A type argument may be `void`, so in a generic body the type `'a` does not say
that there is a value. pass2 refuses the instances where one is needed
(`check_generic_void`, `type_void_misuse`); a backend deciding whether an
expression yields a value has to ask the instance's type (`type_is_void` and
`type_valueless` in `backend.h`), not the node's.

### Generated C

- The output compiles cleanly under `-std=c11 -Wall -Werror` with gcc and
  clang. Helpers are emitted `static __attribute__((unused))`, so unused ones
  don't warn and the C compiler drops them.
- It must not assume the width of `int`; FC targets include 16-bit-int
  platforms. Arithmetic on types narrower than `int` goes through `unsigned`,
  and lengths narrow to `size_t` through `fc_to_size`, which aborts when the
  value does not fit. No check in the output uses C `assert`, so no C compiler
  flag removes one.
- Signed arithmetic goes through unsigned to define overflow:
  `(int32_t)((uint32_t)a + (uint32_t)b)`. Shift counts are masked
  (`a << (b & 31)`). Integer division aborts on a zero divisor and handles
  signed `MIN / -1` explicitly (C leaves it undefined).
- Slice indexing is bounds-checked, and unwrapping an option or result checks
  its tag first; a failed check aborts.
- Struct and union equality compiles to generated comparison functions.
- An FC function takes a `T!` as two C arguments, the code and the payload.
  Passed as one struct it is written in pieces and copied in wider ones, which
  stalls, and gcc and clang don't undo that across an indirect call. The body
  reads a parameter that is only matched on, tested or handed on from the two
  (`begin_result_params`), and puts any other together first.
- A function value is `{ fn_ptr, ctx }`, and every FC function's code takes a
  trailing `void* _ctx`; a C function pointer (`extern (A) -> R`) is a bare
  pointer whose code takes none. Two kinds of wrapper bridge the difference,
  collected by `collect_boundary_code`: a trampoline `fc_ctramp_<name>` drops
  the context, giving a static FC function a C function pointer, and
  `fc_cwrap_<C name>` adds it so an extern can be an FC value (spec §Static
  functions). `&f` of a static function points at a constant
  `fc_fnval_<name>` holding its value, one per function.
- A static function is never captured: an identifier naming a local one from
  inside another function (`ident.is_outer_static_fn`) is emitted as its value.
- `const` is emitted after the type it applies to (east const), so it binds to
  the pointee even when the pointee is itself a pointer (`int32_t* const*`).

### Walkers

A walk that must handle every kind has a `switch` with no `default`, so adding
a kind produces a `-Wswitch` warning at every such site, and
`make check-warnings` fails until each one handles it. These are the child
visitors in `ast.c` (`expr_for_each_child` and friends), the dispatchers
`check_expr_inner` (pass2) and `emit_expr` (codegen), the whole-tree
predicates in pass2 (such as `expr_may_yield_stack`, which decides whether a
loop's value can point into its own frame) and the self-recursion flow
(`sr_flow`), the side-effect test in `facts.c` (`expr_has_side_effects`),
codegen's `expr_structurally_equal`, the language server's node finder
(`find_in_expr`), and the type-kind walkers in `types.c` and codegen
(including `type_ident_eq`). A walk that treats most kinds alike lists them
anyway, and reaches their children through the visitor rather than naming
them itself. A kind that must never reach one of them gets an
explicit case that reports an internal error. A `switch` with a `default`
answers a question about a few kinds; CONTRIBUTING.md lists the ones a new
expression kind usually has to be added to.

A walk that reads the program as written (the language server's, and the
module-reference walk) uses `expr_for_each_written_child`: it visits the
defaults of a function's parameters, and skips the arguments pass2 copied from
them into a call, whose locations are the call's. `expr_for_each_child` is the
program as it runs, and does the opposite.

The type walkers recurse into a struct's fields and a union's payloads with
no record of where they have been, so a `Type` graph never has a cycle. A
field type or payload names another struct, union or enum by a `TYPE_STUB`
carrying its mangled name, never by its `Type`, at the top level and in a
module alike (pass1's `canonicalize_stub_names`, pass2's
`canonicalize_field_stubs`), and code that needs the declaration looks the
name up. A self-referential `struct node = next: node*` is how a cycle would
otherwise form.

Facts that pass2 and codegen both need (a type property's result type, a
built-in member's type, the width of a fixed-size integer, an interpolation
segment's size budget, which operations a marker governs) live in one table or
function, in `types.c` or `facts.c`, that both read. What only the two backends
need (`union_variant_payload`, `needs_eq_func`) is in `backend.c`, and neither
has a copy of its own. The same holds within a pass: a rule that several checks
apply (the length limits in pass2's `static_length_error`, the parser's
`parse_body_lines`) is one function they call.

Walks recurse with the program's nesting, and a long chain such as
`a + b + c + ...` nests one level per operator. The central ones (the parser's
`parse_expr`, `parse_type` and `parse_pattern`, `check_expr`,
`expr_any_child`, `expr_clone`, `emit_expr`, and the commonest type walks) call
`diag_stack_check` at each level. Once the stack used since `main` began is
within 1 MB of its limit (`platform_stack_limit`; at half of a limit under
2 MB), it reports that the program is nested too deeply, as a fatal: a deep
input is a compile error, not a crash, and a language server or an
interactive session goes on. A smaller walk needs no check of its own when it
uses less stack for each level than one that has already passed over the same
tree. A new one that runs before those, or uses more, does. A walk over types has
no location and calls `diag_stack_check_here`, which reports the last one
checked; the parser's limit of 1000 suffixes on a type keeps that rare.

### Memory and re-entry

Everything that lives as long as one compilation (the AST, types, interned
names, diagnostic text) is allocated from the arena and freed with it; the
analysis result in the language server owns its arena. Symbol tables, growable
arrays, token arrays and source buffers are `malloc`ed (through the `x*`
wrappers) and freed by their owner.

The language server runs the front end many times in one process, so a
module-level static in the front end must not carry state from one analysis
into the next. Each one is reset where its pass starts (pass1's error-code
table, the diagnostic counters in `diag_reset_counts`), is drained by its
reader (the const-eval stash, which `analyze()` also clears as it starts, in
case an abort skipped the drain), or is a counter whose value only needs to be
unique (`local_c_name`'s id). The interactive session runs the native backend
once per item, so `x86gen_emit`'s statics are reset when it finishes, in the
same cleanup that frees its tables.

### Const generics

A generic parameter may be an integer value as well as a type. Const
arguments ride the same `Type **` type-argument arrays as type arguments
(`TYPE_CONST_INT` for a value, `TYPE_CONST_EXPR` for an unevaluated
expression), and a fixed array's size can be symbolic until substitution
folds it with `const_type_eval`. Parameter kinds (`GenParamKind`) sit in
arrays parallel to `type_params`.

Constant expressions are evaluated in two places. pass2 folds a module
constant's initializer (`fold_static_let`) or a concrete size, argument or
`static_assert` condition (`fold_to_literal`) in context with
`const_fold_expr`, which evaluates each operator with `try_eval_const`, with
names resolved and diagnostics at hand. `const_type_eval`
evaluates a `TYPE_CONST_EXPR` with no context during substitution, in the
`int64_t` domain of const arguments and sizes, and stashes its errors (see
[Errors](#errors)); `const_eval_typed` is its mode for a function body's
`static_assert` condition, which evaluates each node at the type pass2 gave it,
as the concrete condition is folded. Both places compute every operator with
`const_binary_op`, so they agree with each other and with the emitted C.

## Language server

`fcc --lsp` speaks the Language Server Protocol over stdio. `lsp_main` in
`src/lsp.c` is the message loop. The server is single-threaded and analyzes
lazily: edits only mark documents dirty, and the dirty units are re-analyzed
when the input queue drains or any request arrives, so a burst of keystrokes
costs one analysis.

### Analysis

`analyze()` runs the lexer, parser, pass1 and pass2 over in-memory sources and
keeps the typed AST, symbols and arena alive in an `AnalysisResult` for
queries. When pass2 reports nothing it also runs monomorphization's discovery
and finalize steps, the code `fcc` runs, for the errors only they report (a
chain of instances that runs only through struct fields, a failed
`static_assert` or size in an instance only another generic names); queries
read the same AST either way. It differs from the CLI in four ways:
diagnostics go to a collector, a fatal error aborts only this analysis, pass2
runs past recoverable parse and pass1 errors (so a half-typed line doesn't
blank the rest of the file), and it never runs codegen, so an error only
codegen reports never reaches the editor. It does not require a `main`, so
library files can be analyzed on their own.

`analyze_script()` analyzes an `.fcx` script as a session enters it. The
unit's other sources are the files a session loads first, checked as one
program as `analyze()` checks one; the script is not one of them. Then the
script is parsed as one input (`parse_session_input`) and each item is
entered and checked as a unit (`session_entered_items`,
`session_check_unit`), the code the session runs before compiling a unit.
Where the session stops at an input's first error, the analysis goes on, so
every item is checked; a unit with an error stays chained, so its names
exist for the items after it. The loaded files' diagnostics are replaced by
one on the script's first line saying the session would not start: they
are those files' own units' to report. For the queries, the result's
`program` holds the loaded files' declarations followed by the script's
items as written (a statement as an unnamed `let`), its `units` the units'
tables in order with where each item begins, and `top` the newest table.

Unchanged feed files are not re-lexed on every keystroke: a session-scoped lex
cache keeps their tokens, keyed by path, content hash and flag set.

### Compilation units

Every open document belongs to a unit, and the server keeps one analysis per
unit, shared by all its open documents (`unit_key`). Which unit a document
belongs to depends only on the files on disk, never on the order documents
were opened in:

- **With `lsp.rsp`.** The server walks up from the document's directory for a
  file named `lsp.rsp`. If it finds one that lists the document, the unit is
  exactly what `fcc @lsp.rsp` would compile: its inputs (globbed, resolved
  against the response file's directory), its `--flag`s and its
  `--len-repr`. Nothing else is merged, so the editor resolves names exactly
  as the CLI does. A broken `lsp.rsp` falls back to the rule below and adds
  one diagnostic saying why.
- **Without it.** The unit is the document's directory: the document, its
  sibling `.fc` files and the installed standard library (`FCC_STDLIB_DIR`,
  else the install data directory, else a `stdlib` directory under the
  server's working directory). A stdlib file that is also open or a sibling is
  merged once, matched by canonical path or by identical content.
- **Not listed by the lsp.rsp above it.** The document is analyzed by the
  directory rule, in a unit of its own, and gets one diagnostic saying the
  rsp does not list it. That unit reports nothing about the files the rsp
  does list, so their diagnostics come only from the rsp's unit.
- **A script (`.fcx`).** A unit of its own, `X:<script>`, analyzed by
  `analyze_script` after the files the rules above would give it (the
  lsp.rsp's inputs, else its directory's `.fc` files) and the standard
  library, which a session always loads. An `.fcx` an lsp.rsp lists is never
  one of its program's files.

An open buffer always wins over its file on disk, however an `lsp.rsp` spells
the path (documents are matched by canonical path, `store_find_by_path`).

When a document changes, `flush_dirty` re-analyzes every unit that contains
it, not just the unit it keys: an `lsp.rsp` can list files from other
directories, so one file can belong to several units. Each unit records the
files its last analysis merged for this purpose. Units with no open documents
are dropped.

The editor builds a program for its debugger by the same rule, so it debugs
the program it analyzes: `fc/program` (a request of fcc's own, as
rust-analyzer's `experimental/runnables` is of its) answers with the fcc
inputs of the unit a document keys: `@<lsp.rsp>`, or the document, its
siblings and the stdlib feed, read from disk. A script is no program.

### Diagnostics

Diagnostics are published for every file in a unit, open or not
(`publish_project_diagnostics`), so breaking a file shows errors in the files
that depend on it. A file that goes clean or leaves the unit is cleared with
an empty publish. Standard library files are never reported unless the user
opens one. A diagnostic located in one that isn't open is the user's when
their code causes it (a stdlib generic's `static_assert` fails in the
instance they make, and `fcc` reports it at the `static_assert`), so it
moves to the start of the analysis's primary document, its stdlib location
written into the message. Each diagnostic shows once: in place when its file
is open, moved otherwise. An analysis an error in a stdlib file aborted
already has a note on the primary document naming that file, so that error
is not moved as well.

### Queries

Hover, go-to-definition, completion, CodeLens and inlay hints all read the
typed AST. Because pass2 records resolved symbols and definition locations on
the nodes, most queries are a position lookup followed by reading what pass2
stored. Completion is scope-aware (`complete_scope`), handles member access
(`complete_members`), and treats an `import` statement as its own context
(`complete_import`). In a script, the top-level names in scope at a position
are those of the units whose items begin before it (`analysis_scope_at`):
completion walks that table's chain, newest first, so a name declared again
is offered with its newest type. A function shows its parameters' names and
defaults, read from its declaration (`decl_type_name`); its type has neither.
Built-in intrinsics have no declaration to read, so their
hover text comes from `builtin_docs.inc`.

The AST records a location for each node but not for every token in it, so
a few queries read the source text around a node: the type name inside a
written annotation (`consider_type_annotation`), the name after a declaration
keyword (`kw_name_col`, `let_name_col`), the keyword a built-in was spelled
with, and the statement being typed during `import` completion. Every such
scan is bounded by the line index (`line_start`), because the AST may come
from an older version of the text than the one being scanned.

If the lexer aborted (a stray tab, an unterminated string), the fresh
analysis has no types. Queries then use the unit's last analysis that did
type-check (`query_result`), whose positions may be off for the line being
edited; diagnostics always come from the fresh analysis.

On Windows, the server does not discover `lsp.rsp` files, sibling files or
the installed standard library (those need POSIX directory walking), so each
document is its own unit.

The editor extension in `editors/vscode/` is a thin client that starts
`fcc --lsp` and restarts it if it exits.

## Interactive session

`fcc --interactive` (`repl_main` in `src/repl.c`) compiles and runs FC as it
is entered; the spec's §Interactive sessions gives the rules. The design
point is that nothing entered is checked or compiled twice: each item of an
input is a **unit**, compiled once against the session so far, and the
running program accumulates the units' code.

### Units

`parse_session_input` reads an input as items: declarations, as at the top of
a file, and statements, as in a function body. Each item becomes a little
program of top-level declarations, built and checked by the session's front
end in `src/session.c` (`session_entered_items`, `session_check_unit`), which
the language server's script analysis also runs; `compile_unit` then
compiles it:

- a `let` is itself, marked `is_session`; one that does not bind a function is
  a session binding, a global whose initializer may be any expression (pass2
  skips the constant rule for it, and does not let it see its
  own name);
- a statement is a `let it = <statement>` marked `is_session_stmt`, which may
  be `void` (then the unit's table drops `it`, so nothing is bound);
- a destructuring `let` is several items (`session_entered_items`): a hidden
  session binding of `{ let <pattern> = <init>; { a, b } }`, the bound names
  as a tuple, then a `let` per name taking it out of that tuple. The pattern is
  checked once, where the user wrote it, and each name is a session binding
  of its own. The units remember their item, so a failure undoes all of them;
  `let _ = v`, which binds nothing, is the statement `{ let _ = v }`;
- a type, module, error group or import is as written.

Before an input is parsed, `run_input` takes a `#line N "file"` off its head
(the form an editor sends a selection in) and lexes the rest as that file's
lines from N. An input indented as a whole is lexed with the common
indentation removed (`session_common_indent`, `session_dedent`), then its
tokens' columns are put back: the layout pass works from columns, and the
parser never reads them. For an input from a file, the session reads the names the file
declares at its left margin (`read_file_decls`) and prints the input's
diagnostics through a sink (`from_file_diag`) that turns an undefined name
the file declares into "not defined in this session yet", with its line.

Each unit runs pass1, pass2 and the monomorphization steps on its own
program, with three settings that make the steps incremental, each a no-op
outside a session:

- **Chained symbol tables.** The unit's top-level `SymbolTable` has `outer`
  set to the table before it, and every lookup in pass1 and pass2 that falls
  through the current table continues along `outer`, so a name resolves to
  its newest declaration (shadowing). The redefinition checks look in the
  unit's own table only (`own_table`). A table is never written again once
  its unit is compiled, so the `Symbol` pointers the unit's AST holds stay
  valid, and the iterating steps of pass1 and pass2 (resolved-symbol binding,
  module parents, kind inference, cycle checks) see only the new unit.
- **A root per unit.** `pass1_set_global_root` gives the unit's global names
  their own C root, `fc__<n>`, so a name declared again gets new C symbols
  and new generic-instance names, and what was compiled against the old one
  keeps it.
- **Watermarks.** `mono_discover_transitive_from` and
  `mono_finalize_types_from` process only the instances the unit registered,
  and `error_codes_set_append` numbers its error groups after the ones before
  instead of renumbering every code.

`x86gen_emit_unit` compiles the unit into an object of its own: its
functions, its globals, the generic instances from the watermark on, and a
**runner** in place of the C entry point. The runner runs the unit's
initializers, then calls the continuation it was passed, which does not
return, so the frame holding what the initializers built on the stack lives
as long as the session (as a program's lives in `main`). A `return` at the
prompt returns from the runner instead, which ends the session. The C
environment (headers, defines, the probe of extern layouts) is built from
every declaration of the session, since the unit's code may name an extern
an earlier unit declared. For a unit that binds a value, `x86gen_emit_unit`
also returns a value descriptor (`X86Desc` in `x86gen.h`): the type's layout,
from which the session shows the value.

### Processes and linking

The supervisor (the `fcc` process) owns the terminal, the compiler and the
linker. The holder, forked from it before anything runs, owns the running
program. Both see one region of address space reserved at startup, and the
libraries (libm, `-l`) are loaded before the fork, so an address the
supervisor computes is valid in the holder. The linker finds them
(`elf_shared_libs`): one search and one linker script reader, shared with
`--native`, since a `-l` name is often a script (`libm.so`) that `dlopen` would
refuse.

`link_unit` places a unit's sections in the region and resolves its symbols:
its own, then the units before it (by name, in the session's symbol map), then
the libraries (`dlsym`). A call to a library goes through a jump stub, and a
GOT reference through a slot, both in the region, since a library is out of
32-bit reach of the region. The supervisor sends the linked bytes to the
holder, which writes them in place.

To run a unit, the holder forks: the child calls the runner, and when the
continuation is reached the statement is done. The child then shows the
value (in a further child, so a dangling pointer cannot end the session),
tells its parent it has taken over, and serves the supervisor from then on;
the parent exits. If the child dies instead (an abort, Ctrl+C), the parent is
still the holder, holding the session as it was before the statement. The
supervisor adopts the exited holders (`PR_SET_CHILD_SUBREAPER`) and reaps
them.

The holder runs on a large stack of its own (256 MB, reserved), since every
statement's frames stay on it; under AddressSanitizer it keeps the process's.

### Undoing

An input compiles and links all of its units before any runs. A failure
there undoes the whole input (`undo_input`): the tables, the import scope
entries, the instance table, the symbol map (through an undo log) and the
region's allocation, none of which reached the holder. A unit that fails at
run time undoes only the front end's record of it and of the units after it
(`undo_declarations`): its code stays loaded, unreferenced. Undone tables are
not freed, since generic instances may still point into them.
