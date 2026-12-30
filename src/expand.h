#pragma once
#include "ast.h"
#include "monomorph.h"

/* Put the bodies of sequence functions into the loops that run them, where the
 * loop names the function (see expand.c). Run between monomorphization and a
 * backend; it changes no meaning, so a caller may leave it out. */
void expand_sequences(Program *prog, MonoTable *mono, Arena *arena, InternTable *intern);
