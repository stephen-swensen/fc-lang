#pragma once
#include "token.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdbool.h>
#include <setjmp.h>

typedef struct SrcLoc {
    const char *filename;
    int line;
    int col;
} SrcLoc;

static inline SrcLoc loc_from_token(const Token *t) {
    return (SrcLoc){ .filename = NULL, .line = t->line, .col = t->col };
}

void diag_set_filename(const char *filename);

/* The filename used for a SrcLoc that carries none. */
const char *diag_filename(void);

/* Report error and increment error count. */
void diag_error(SrcLoc loc, const char *fmt, ...);

/* Report error and abort compilation. */
_Noreturn void diag_fatal(SrcLoc loc, const char *fmt, ...);

/* Report error with no location ("fcc: error: msg"). */
_Noreturn void diag_fatal_simple(const char *fmt, ...);

/* The same, without aborting: the error is counted, as diag_error's are. */
void diag_error_simple(const char *fmt, ...);

/* Errors so far, those counted while muted included. */
int diag_error_count(void);

/* Muting, for a check whose errors a later check of the same code reports
 * (pass2's recursion inference). While muted, diag_error only counts. Returns
 * the previous state, for the caller to restore. A fatal still reports. */
bool diag_mute(bool muted);
/* The errors counted while muted, and forgetting those after the first `keep`. */
int diag_muted_count(void);
void diag_forget_muted(int keep);

/* Speculative parsing. Between diag_speculate_begin() and the matching
 * diag_speculate_end(), errors are held back and not counted. end(mark, true)
 * keeps them: they are reported (and counted) once the outermost speculation
 * ends. end(mark, false) drops the ones held since `mark`: the caller
 * backtracked, so they describe a reading it abandoned. Speculations nest. A
 * fatal reports everything held first. */
int diag_speculate_begin(void);
void diag_speculate_end(int mark, bool keep);

/* ---- Stack guard ----
 *
 * The compiler's walks recurse with the program's nesting, and a long chain
 * such as a + b + c + ... nests one level per operator. A walk that can go
 * deep checks the stack at each level, so an input too deep for it is an error
 * and not a crash. */

/* Measure the stack from here. main calls it first. */
void diag_stack_init(void);

/* Whether all but a margin of the stack is used. */
bool diag_stack_low(void);

/* Fatal, at loc, when the stack is low. */
void diag_stack_check(SrcLoc loc);

/* The same for a walk over something that carries no location, such as a type:
 * the error is reported where diag_stack_check last looked. */
void diag_stack_check_here(void);

/* ---- Server mode (fcc --lsp) ----
 *
 * By default diagnostics print to stderr and diag_fatal* calls exit(1). The
 * language server instead collects diagnostics through a sink and turns a fatal
 * into a longjmp, so a lexer error in a half-typed file ends one analysis
 * rather than the process. */

/* A sink receives the resolved location (filename already defaulted from
 * diag_filename() when the SrcLoc carried none) and the formatted message text
 * with no "file:line:col: error: " prefix. */
typedef void (*DiagSink)(SrcLoc loc, const char *msg, void *userdata);

/* Install a sink: diag_error/diag_fatal/diag_fatal_simple route their message
 * here instead of stderr. Pass NULL to restore stderr printing. */
void diag_set_sink(DiagSink sink, void *userdata);

/* Zero the error count (and drop anything a speculation held) before starting
 * a fresh analysis. */
void diag_reset_counts(void);

/* Register a recovery point: while set (non-NULL), diag_fatal/diag_fatal_simple
 * longjmp(env, 1) instead of exit(1), aborting one analysis without killing the
 * process. Pass NULL to restore exit(1). */
void diag_set_abort_jmp(jmp_buf *env);
