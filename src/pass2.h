#pragma once
#include "ast.h"
#include "pass1.h"
#include "monomorph.h"

/* Run pass 2: type-check all expressions, fill in type annotations.
 * `arena` owns the type nodes pass2 synthesizes (widened/option/pointer types,
 * substitutions, scopes); they are referenced from the AST, so it must outlive
 * the AST. Pass the same arena that owns the AST; the caller frees it. */
void pass2_check(Program *prog, SymbolTable *symtab, InternTable *intern, MonoTable *mono,
                  FileImportScopes *file_scopes, Arena *arena);

/* The companion module of the type `type_sym`, written `name`, as pass2's
 * own name resolution pairs it (companion_of) from a scope: inside module
 * `mod`, or with `mod` NULL at the top level of a file whose imports are
 * `file_imports` (NULL for none), in namespace `ns`. NULL when `name` there
 * does not resolve to `type_sym`'s type or it has no companion. For the
 * editor, whose type annotations carry no resolved companion. */
Symbol *pass2_companion_module_at(SymbolTable *symtab, FileImportScopes *file_scopes,
                                  InternTable *intern, Symbol *mod,
                                  ImportTable *file_imports, const char *ns,
                                  Symbol *type_sym, const char *name);

/* Free the state a compilation's front end built (the tables pass1 and pass2
 * fill, the instance list, the intern hash array) and then the arena, which
 * holds the AST, the types and the interned names. fcc and the language
 * server both tear a compilation down with it. */
void front_end_free(SymbolTable *symtab, InternTable *intern, MonoTable *mono,
                    FileImportScopes *file_scopes, Arena *arena);
