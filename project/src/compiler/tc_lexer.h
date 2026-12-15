/**
 * tc_lexer.h - Hand-written Type-C lexer.
 *
 * Streaming: tc_lexer_next() returns one token at a time. The lexer is
 * stateless beyond its cursor; it does not allocate (tokens point into the
 * source buffer). Newline-sensitivity (the synthetic STMT_END before a
 * line-leading `(`/`[`/`++`/`--`) and the `<` generics-open disambiguation are
 * handled above the raw lexer and are TODO for a later iteration.
 */

#ifndef TC_LEXER_H
#define TC_LEXER_H

#include <stddef.h>
#include <stdint.h>

#include "tc_token.h"

typedef struct tc_lexer {
    const char *src;        /* start of buffer */
    const char *cur;        /* current position */
    const char *end;        /* one past the last byte */
    const char *line_start; /* start of the current line (for columns) */
    uint32_t    line;       /* 1-based */
    const char *open_comment;                /* a block comment that reached the end of input */
    uint32_t    open_line, open_col;
    int         comment_reported;
} tc_lexer;

void tc_lexer_init(tc_lexer *lx, const char *src, size_t len);

/* Returns the next token. At end of input, returns TC_TOK_EOF repeatedly. */
tc_token tc_lexer_next(tc_lexer *lx);

#endif /* TC_LEXER_H */
