/**
 * tc_token.h - Lexical tokens for Type-C.
 *
 * Token kinds follow the grammar. Note the deliberate
 * asymmetry around `>`: `<<` is a single token, but `>>` is lexed as two `>`
 * tokens so nested generics `Foo<Bar<T>>` close cleanly (the parser treats a
 * run of `>` per-token). `>>=` is still one token. The keyword set is generated
 * from the TC_KEYWORDS X-list below.
 */

#ifndef TC_TOKEN_H
#define TC_TOKEN_H

#include <stddef.h>
#include <stdint.h>

/* Reserved keywords. Contextual identifiers (`array`, `self`, `variant`) are lexed as
 * TC_TOK_IDENT and recognised by the parser where the grammar allows them. */
#define TC_KEYWORDS(X)                 \
    X(FROM, "from")                    \
    X(IMPORT, "import")                \
    X(AS, "as")                        \
    X(NAMESPACE, "namespace")          \
    X(EXTERN, "extern")                \
    X(LOCAL, "local")                  \
    X(FN, "fn")                        \
    X(CFN, "cfn")                      \
    X(LET, "let")                      \
    X(CONST, "const")                  \
    X(TYPE, "type")                    \
    X(STRUCT, "struct")                \
    X(ENUM, "enum")                    \
    X(INTERFACE, "interface")          \
    X(CLASS, "class")                  \
    X(IMPL, "impl")                    \
    X(PROTOTYPE, "prototype")          \
    X(FOR, "for")                      \
    X(MUT, "mut")                      \
    X(IF, "if")                        \
    X(ELSE, "else")                    \
    X(MATCH, "match")                  \
    X(WHILE, "while")                  \
    X(DO, "do")                        \
    X(FOREACH, "foreach")              \
    X(IN, "in")                        \
    X(RETURN, "return")                \
    X(BREAK, "break")                  \
    X(CONTINUE, "continue")            \
    X(NEW, "new")                      \
    X(THIS, "this")                    \
    X(NULL_, "null")                   \
    X(TRUE, "true")                    \
    X(FALSE, "false")                  \
    X(VOID, "void")                    \
    X(NEVER, "never")                  \
    X(INT, "int")                      \
    X(UINT, "uint")                    \
    X(BYTE, "byte")                    \
    X(BOOL, "bool")                    \
    X(STRING, "string")                \
    X(F32, "f32")                      \
    X(F64, "f64")                      \
    X(CHANNEL, "channel")              \
    X(SENDER, "sender")                \
    X(RECEIVER, "receiver")            \
    X(INBOX, "inbox")                  \
    X(PROCESS, "process")              \
    X(CORO, "coro")                    \
    X(SPAWN, "spawn")                  \
    X(SHARED, "shared")                \
    X(WITH, "with")                    \
    X(WHEN, "when")                    \
    X(YIELD, "yield")                  \
    X(SELECT, "select")                \
    X(THROW, "throw")                  \
    X(UNREACHABLE, "unreachable")      \
    X(IS, "is")                        \
    X(OVERRIDE, "override")            \
    X(STATIC, "static")                \
    X(OPAQUE, "opaque")                \
    X(SELF, "Self")
/* `partial`, `readonly`, `returnof` are reserved in the spec but UNUSED in the
 * grammar — the reference lexes them as ordinary identifiers, so we don't make
 * them keywords (a `correct/` test uses `let partial = …`). */

typedef enum tc_token_kind {
    TC_TOK_EOF = 0,
    TC_TOK_ERROR,

    /* identifiers & literals */
    TC_TOK_IDENT,
    TC_TOK_WILDCARD, /* a lone `_` */
    TC_TOK_INT,      /* integer literal (base/suffix in tc_token) */
    TC_TOK_FLOAT,    /* f32 literal (had `f`/`F` suffix) */
    TC_TOK_DOUBLE,   /* f64 literal */
    TC_TOK_STR,      /* "..." */
    TC_TOK_BINSTR,   /* b"..." */

    /* punctuation */
    TC_TOK_LPAREN, TC_TOK_RPAREN,
    TC_TOK_LBRACKET, TC_TOK_RBRACKET,
    TC_TOK_LBRACE, TC_TOK_RBRACE,
    TC_TOK_COMMA, TC_TOK_COLON, TC_TOK_SEMICOLON,
    TC_TOK_DOT, TC_TOK_ELLIPSIS,
    TC_TOK_ARROW,     /* -> */
    TC_TOK_FATARROW,  /* => */

    /* operators */
    TC_TOK_PLUS, TC_TOK_MINUS, TC_TOK_STAR, TC_TOK_SLASH, TC_TOK_PERCENT,
    TC_TOK_INC, TC_TOK_DEC,
    TC_TOK_ASSIGN, TC_TOK_REBIND, /* =  := */
    TC_TOK_PLUS_ASSIGN, TC_TOK_MINUS_ASSIGN, TC_TOK_STAR_ASSIGN,
    TC_TOK_SLASH_ASSIGN, TC_TOK_PERCENT_ASSIGN,
    TC_TOK_AMP_ASSIGN, TC_TOK_PIPE_ASSIGN, TC_TOK_CARET_ASSIGN,
    TC_TOK_SHL_ASSIGN, TC_TOK_SHR_ASSIGN, /* <<=  >>= */
    TC_TOK_EQ, TC_TOK_NE, TC_TOK_LT, TC_TOK_GT, TC_TOK_LE, TC_TOK_GE,
    TC_TOK_AMP, TC_TOK_PIPE, TC_TOK_CARET, TC_TOK_TILDE, TC_TOK_BANG,
    TC_TOK_ANDAND, TC_TOK_OROR, TC_TOK_COALESCE, /* && || ?? */
    TC_TOK_SHL, /* <<  (>> is two TC_TOK_GT) */
    TC_TOK_GENOPEN, /* `<` immediately followed by a type-start: opens generic args */
    TC_TOK_QUESTION, TC_TOK_QDOT, /* ?  ?. */
    TC_TOK_HASH, /* # */
    TC_TOK_AT,   /* @ */

    /* keywords (generated) */
    TC_KW__FIRST,      /* sentinel: every kind after this one is a keyword */
#define X(name, str) TC_KW_##name,
    TC_KEYWORDS(X)
#undef X

    TC_TOK__COUNT
} tc_token_kind;

/* A word-shaped token: an identifier, or a keyword standing where a NAME is expected.
 * Import path segments are FILE NAMES and have no relationship to the type grammar, so
 * `from std._ffi.string import *` must parse — `string` there names a file, not a type.
 * The reference accepts these; rejecting them made a shipped module unreachable. */
#define TC_TOK_IS_WORD(k) ((k) == TC_TOK_IDENT || (k) > TC_KW__FIRST)

typedef enum { TC_NUM_OK, TC_NUM_BAD_SUFFIX, TC_NUM_BAD_DIGIT, TC_NUM_BAD_SEPARATOR } tc_num_err;
/* Why a TC_TOK_ERROR token is one. */
typedef enum { TC_LEX_UNEXPECTED, TC_LEX_UNTERMINATED_STRING, TC_LEX_UNTERMINATED_COMMENT } tc_lex_err;

typedef struct tc_token {
    tc_token_kind kind;
    const char   *start; /* points into the source buffer */
    uint32_t      len;
    uint32_t      line;  /* 1-based */
    uint32_t      col;   /* 1-based, in bytes */
    uint8_t       num_base;   /* 10/16/8/2 for TC_TOK_INT, else 0 */
    uint8_t       num_suffix; /* 'u' | 'i' | 'f' | 0 */
    uint8_t       num_err;    /* tc_num_err; on a TC_TOK_ERROR token, tc_lex_err */
} tc_token;

/* Human-readable name of a token kind (for diagnostics / debugging). */
const char *tc_token_kind_name(tc_token_kind kind);

/* If [s, s+n) is a reserved keyword, returns its TC_KW_* kind; else
 * TC_TOK_IDENT. */
tc_token_kind tc_keyword_lookup(const char *s, size_t n);

#endif /* TC_TOKEN_H */
