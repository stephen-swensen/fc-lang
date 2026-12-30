#pragma once

typedef enum {
    /* Literals */
    TOK_INT_LIT,
    TOK_FLOAT_LIT,
    TOK_STRING_LIT,
    TOK_CSTRING_LIT,
    TOK_CHAR_LIT,

    /* Identifiers */
    TOK_IDENT,
    TOK_TYPE_VAR,       /* 'a, 'b */

    /* Keywords */
    TOK_LET,
    TOK_MUT,
    TOK_STRUCT,
    TOK_UNION,
    TOK_ENUM,
    TOK_ERROR_KW,       /* 'error': error-group declaration, or the i32 display alias in type position */
    TOK_MODULE,
    TOK_NAMESPACE,
    TOK_IMPORT,
    TOK_FROM,
    TOK_AS,
    TOK_EXTERN,
    TOK_PRIVATE,
    TOK_MATCH,
    TOK_WITH,
    TOK_WHEN,
    TOK_IF,
    TOK_THEN,
    TOK_ELSE,
    TOK_FOR,
    TOK_IN,
    TOK_LOOP,
    TOK_DO,
    TOK_BREAK,
    TOK_CONTINUE,
    TOK_RETURN,
    TOK_DEFER,
    TOK_IGNORE,
    TOK_YIELD,
    TOK_YIELD_ALL,
    TOK_SOME,
    TOK_TRUE,
    TOK_FALSE,
    TOK_NONE,
    TOK_OK,
    TOK_ERR,
    TOK_VOID,
    TOK_GUARDED,
    TOK_UNGUARDED,
    TOK_CHECKED,
    TOK_UNCHECKED,

    /* Built-in operators (reserved identifiers) */
    TOK_ALLOC,
    TOK_ALLOCA,
    TOK_ALLOC_COPY,
    TOK_FREE,
    TOK_SIZE_OF,
    TOK_ALIGN_OF,
    TOK_BIT_CAST,
    TOK_ENUM_OF,        /* enum_of(E, x): checked integer-to-enum conversion, yields E? */
    TOK_DEFAULT,
    TOK_CONST,
    TOK_ASSERT,
    TOK_STATIC_ASSERT,  /* static_assert: compile-time instantiation predicate */
    TOK_ERROR_NAME,     /* error_name: declared-error name lookup */
    TOK_ATOMIC_LOAD,    /* atomic_load_acquire */
    TOK_ATOMIC_STORE,   /* atomic_store_release */
    TOK_ATOMIC_FETCH_ADD, /* atomic_fetch_add */
    TOK_ATOMIC_FETCH_SUB, /* atomic_fetch_sub */
    TOK_ATOMIC_EXCHANGE,  /* atomic_exchange */
    TOK_ATOMIC_CAS,       /* atomic_compare_exchange */
    TOK_VOLATILE_LOAD,  /* volatile_load */
    TOK_VOLATILE_STORE, /* volatile_store */
    TOK_ASM,            /* asm */
    /* String interpolation */
    TOK_INTERP_START,       /* leading text of interpolated string */
    TOK_CINTERP_START,      /* leading text of interpolated cstring */
    TOK_INTERP_MID,         /* middle text between interpolation segments */
    TOK_INTERP_END,         /* trailing text of interpolated string */
    TOK_FMT_SPEC,           /* format specifier e.g. "d", "04x", "8.2f" */

    /* Operators */
    TOK_PLUS,           /* + */
    TOK_MINUS,          /* - */
    TOK_STAR,           /* * */
    TOK_SLASH,          /* / */
    TOK_PERCENT,        /* % */
    TOK_AMP,            /* & */
    TOK_PIPE,           /* | */
    TOK_CARET,          /* ^ */
    TOK_TILDE,          /* ~ */
    TOK_BANG,           /* ! */
    TOK_EQ,             /* = */
    TOK_EQEQ,          /* == */
    TOK_BANGEQ,         /* != */
    TOK_LT,            /* < */
    TOK_GT,             /* > */
    TOK_LTEQ,          /* <= */
    TOK_GTEQ,          /* >= */
    TOK_COMPARE,        /* the operator of an EXPR_BINARY made of compare(a, b); never lexed */
    TOK_LTLT,          /* << */
    TOK_GTGT,          /* >> */
    TOK_AMPAMP,         /* && */
    TOK_PIPEPIPE,       /* || */
    TOK_ARROW,          /* -> */
    TOK_DOTDOT,         /* .. */
    TOK_ELLIPSIS,       /* ... */
    TOK_DOT,            /* . */
    TOK_COLONCOLON,     /* :: */
    TOK_COLON,          /* : */
    TOK_COMMA,          /* , */
    TOK_QUESTION,       /* ? */
    TOK_SEMICOLON,      /* ; */

    /* Delimiters */
    TOK_LPAREN,         /* ( */
    TOK_RPAREN,         /* ) */
    TOK_LBRACKET,       /* [ */
    TOK_RBRACKET,       /* ] */
    TOK_LBRACE,         /* { */
    TOK_RBRACE,         /* } */

    /* Layout */
    TOK_NEWLINE,
    TOK_INDENT,
    TOK_DEDENT,

    /* Preprocessor */
    TOK_HASH_IF,
    TOK_HASH_ELSE,
    TOK_HASH_ELSE_IF,
    TOK_HASH_END,
    TOK_HASH_EMBED,     /* #embed "path": replaced by a string literal in the lexer */
    TOK_HASH_FLAG,      /* #flag name: replaced by a string literal in the lexer */

    /* Special */
    TOK_EOF,
    TOK_ERROR,

    TOK_COUNT
} TokenKind;

typedef struct Token {
    TokenKind kind;
    const char *start;  /* pointer into source buffer */
    int length;
    int line;
    int col;
    /* A string the lexer made from `#flag name` or `#embed "path"`, or from a
     * multi-line literal (or a part of one, between segments): its body as
     * literal text (escaped, no quotes), interned. NULL for any other
     * literal, whose body is start/length less the quotes. start/length still cover the source text of the form. */
    const char *lit;
    int lit_len;
} Token;

const char *token_kind_name(TokenKind kind);
