/* builtin.c: the built-in declarations written in FC (see builtin.h). */

#include "builtin.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"
#include <stdlib.h>
#include <string.h>

static const char SOURCE[] = {
#include "allocator_fc.h"       /* generated from allocator.fc */
    0
};

bool is_builtin_file(const char *filename) {
    return filename && strcmp(filename, BUILTIN_FILE) == 0;
}

bool is_builtin_decl_type(const char *name) {
    return strcmp(name, "allocator") == 0 || strcmp(name, "allocator_ops") == 0 ||
           strcmp(name, "seq") == 0;
}

bool builtin_wanted(const Token *tokens, int count) {
    static const char *const names[] = { "allocator", "allocator_ops", "heap" };
    for (int i = 0; i < count; i++) {
        if (tokens[i].kind == TOK_YIELD || tokens[i].kind == TOK_YIELD_ALL) return true;
        /* `seq` is a likely name for a value, so only a use as a type counts. */
        if (tokens[i].kind == TOK_IDENT && tokens[i].length == 3 && i + 1 < count &&
            tokens[i + 1].kind == TOK_LT && memcmp(tokens[i].start, "seq", 3) == 0)
            return true;
        if (tokens[i].kind != TOK_IDENT) continue;
        for (size_t j = 0; j < sizeof names / sizeof names[0]; j++)
            if (tokens[i].length == (int)strlen(names[j]) &&
                memcmp(tokens[i].start, names[j], strlen(names[j])) == 0)
                return true;
    }
    return false;
}

const char *builtin_source(int *len) {
    if (len) *len = (int)sizeof SOURCE - 1;
    return SOURCE;
}

Program *builtin_parse(Arena *arena, InternTable *intern) {
    diag_set_filename(BUILTIN_FILE);
    Lexer lexer = {0};
    lexer_init(&lexer, SOURCE, intern, NULL, 0);
    lexer.filename = BUILTIN_FILE;
    int count;
    Token *tokens = lexer_tokenize(&lexer, &count);
    Program *prog = parse_file(tokens, count, BUILTIN_FILE, NULL, 0, arena, intern);
    free(tokens);
    return prog;
}
