#pragma once
#include "ast.h"
#include "common.h"

/* The declarations that are part of the language but written in FC
 * (src/allocator.fc): the allocator types and the functions that alloc and
 * free call for an allocator operand. They join a program only when one of
 * its files uses their names, so any other program is compiled as if they did
 * not exist. */

/* The file name their source locations carry. No file has it. */
#define BUILTIN_FILE "<built-in>"

/* What a backend calls for alloc(..., mem) and free(p, mem). Both take a
 * pointer to the allocator first, and FC's context argument last. */
#define ALLOCATOR_TAKE "fc__allocator__take"
#define ALLOCATOR_GIVE "fc__allocator__give"

bool is_builtin_file(const char *filename);

/* Whether `name` is a type those declarations declare. */
bool is_builtin_decl_type(const char *name);

/* Whether a file's tokens use one of their names. */
bool builtin_wanted(const Token *tokens, int count);

/* Their source text, NUL-terminated, and its length. */
const char *builtin_source(int *len);

/* Parse them, as parse_file does one of the program's files. */
Program *builtin_parse(Arena *arena, InternTable *intern);
