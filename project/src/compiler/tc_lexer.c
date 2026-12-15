/**
 * tc_lexer.c - Hand-written Type-C lexer. See tc_lexer.h.
 */

#include "tc_lexer.h"

static int is_digit(int c)  { return c >= '0' && c <= '9'; }
static int is_hex(int c)    { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int is_alpha(int c)  { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int is_id_start(int c) { return is_alpha(c) || c == '_'; }
static int is_id_cont(int c)  { return is_alpha(c) || is_digit(c) || c == '_'; }

void tc_lexer_init(tc_lexer *lx, const char *src, size_t len) {
    lx->src = src;
    lx->cur = src;
    lx->end = src + len;
    lx->line_start = src;
    lx->line = 1;
    lx->open_comment = NULL;
    lx->comment_reported = 0;
}

static int at_end(tc_lexer *lx) { return lx->cur >= lx->end; }
static char peek(tc_lexer *lx)  { return at_end(lx) ? '\0' : *lx->cur; }
static char peek_at(tc_lexer *lx, int n) {
    return (lx->cur + n >= lx->end) ? '\0' : lx->cur[n];
}

static tc_token make(tc_lexer *lx, tc_token_kind k, const char *start,
                     uint32_t line, uint32_t col) {
    tc_token t;
    t.kind = k;
    t.start = start;
    t.len = (uint32_t)(lx->cur - start);
    t.line = line;
    t.col = col;
    t.num_base = 0;
    t.num_suffix = 0;
    t.num_err = TC_NUM_OK;
    return t;
}

static void newline(tc_lexer *lx) {
    lx->line++;
    lx->line_start = lx->cur; /* cur already past the '\n' */
}

/* Skip whitespace and both comment forms, tracking line numbers. */
static void skip_trivia(tc_lexer *lx) {
    for (;;) {
        if (at_end(lx)) return;
        char c = *lx->cur;
        if (c == '\n') { lx->cur++; newline(lx); }
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') { lx->cur++; }
        else if (c == '/' && peek_at(lx, 1) == '/') {
            lx->cur += 2;
            while (!at_end(lx) && *lx->cur != '\n') lx->cur++;
        } else if (c == '/' && peek_at(lx, 1) == '*') {
            const char *open = lx->cur;
            uint32_t oline = lx->line, ocol = (uint32_t)(open - lx->line_start) + 1;
            lx->cur += 2;
            while (!at_end(lx) && !(*lx->cur == '*' && peek_at(lx, 1) == '/')) {
                if (*lx->cur == '\n') { lx->cur++; newline(lx); }
                else lx->cur++;
            }
            if (!at_end(lx)) lx->cur += 2; /* consume the closing star-slash */
            else if (!lx->open_comment) { lx->open_comment = open; lx->open_line = oline; lx->open_col = ocol; }
        } else {
            return;
        }
    }
}

static tc_token scan_ident(tc_lexer *lx, const char *start, uint32_t line, uint32_t col) {
    while (!at_end(lx) && is_id_cont(*lx->cur)) lx->cur++;
    size_t n = (size_t)(lx->cur - start);
    if (n == 1 && start[0] == '_') return make(lx, TC_TOK_WILDCARD, start, line, col);
    tc_token_kind k = tc_keyword_lookup(start, n);
    return make(lx, k, start, line, col);
}

/* A numeric literal may not run straight into more word characters.
 *
 * `42u32` would otherwise lex as `42u` followed by a separate `32`, and a bare `32` is a legal
 * expression statement whose value is discarded — so the program compiles and silently means
 * something other than what was written. Anyone arriving from a language with sized integers
 * writes this on their first day. The run is consumed so the caret underlines all of `42u32`,
 * and the token is marked for the parser to report. */
static void num_eat_trailing(tc_lexer *lx, tc_token *t) {
    if (!is_id_cont(peek(lx))) return;
    while (is_id_cont(peek(lx))) lx->cur++;
    t->len = (uint32_t)(lx->cur - t->start);
    t->num_err = TC_NUM_BAD_SUFFIX;
}

static int is_base_digit(char c, int base) {
    if (base == 16) return is_hex(c);
    return c >= '0' && c < '0' + base;
}

/* Digits of `base` with `_` between them. Returns 1 when an underscore does not stand between two digits. */
static int scan_digits(tc_lexer *lx, int base) {
    int bad = 0, after_digit = 0, seen = 0;
    for (;;) {
        char c = peek(lx);
        if (is_base_digit(c, base)) after_digit = 1;
        else if (c == '_') { bad |= !after_digit; after_digit = 0; }
        else break;
        seen = 1;
        lx->cur++;
    }
    return bad | (seen && !after_digit);
}

static tc_token scan_number(tc_lexer *lx, const char *start, uint32_t line, uint32_t col) {
    uint8_t base = 10;
    int is_float = 0;
    uint8_t suffix = 0;

    if (*lx->cur == '0' && (peek_at(lx, 1) == 'x' || peek_at(lx, 1) == 'X' ||
                            peek_at(lx, 1) == 'b' || peek_at(lx, 1) == 'B' ||
                            peek_at(lx, 1) == 'o' || peek_at(lx, 1) == 'O')) {
        char b = peek_at(lx, 1);
        lx->cur += 2;
        base = (b == 'x' || b == 'X') ? 16 : (b == 'b' || b == 'B') ? 2 : 8;
        const char *digits = lx->cur;
        int bad_sep = scan_digits(lx, base);
        int has_digits = lx->cur != digits;
        if (has_digits && (peek(lx) == 'u' || peek(lx) == 'i')) { suffix = (uint8_t)peek(lx); lx->cur++; }
        tc_token t = make(lx, TC_TOK_INT, start, line, col);
        t.num_base = base; t.num_suffix = suffix;
        num_eat_trailing(lx, &t);
        if (!has_digits || (t.num_err && !suffix)) t.num_err = TC_NUM_BAD_DIGIT;
        else if (bad_sep && !t.num_err) t.num_err = TC_NUM_BAD_SEPARATOR;
        return t;
    }

    /* decimal / float; `start` may point at a leading '.' */
    int bad_sep = 0;
    if (*start == '.') {
        is_float = 1;
        lx->cur++;                          /* consume the leading '.' (else cur never advances → infinite loop) */
        bad_sep |= scan_digits(lx, 10);
    } else {
        bad_sep |= scan_digits(lx, 10);
        if (peek(lx) == '.' && is_digit(peek_at(lx, 1))) {
            is_float = 1; lx->cur++;            /* '.' */
            bad_sep |= scan_digits(lx, 10);
        }
    }
    if (peek(lx) == 'e' || peek(lx) == 'E') {
        is_float = 1; lx->cur++;
        if (peek(lx) == '+' || peek(lx) == '-') lx->cur++;
        bad_sep |= scan_digits(lx, 10);
    }
    tc_token t;
    if (peek(lx) == 'f' || peek(lx) == 'F') {
        lx->cur++;
        t = make(lx, TC_TOK_FLOAT, start, line, col);
        t.num_suffix = 'f';
    } else if (is_float) {
        t = make(lx, TC_TOK_DOUBLE, start, line, col);
    } else {
        if (peek(lx) == 'u' || peek(lx) == 'i') { suffix = (uint8_t)peek(lx); lx->cur++; }
        t = make(lx, TC_TOK_INT, start, line, col);
        t.num_base = 10; t.num_suffix = suffix;
    }
    num_eat_trailing(lx, &t);
    if (bad_sep) t.num_err = TC_NUM_BAD_SEPARATOR;
    return t;
}

/* Scans a string body after the opening quote has NOT yet been consumed.
 * `kind` is TC_TOK_STR or TC_TOK_BINSTR; `quote_off` is how many chars to skip
 * to reach the opening quote (0 for "..", 1 for b".."). */
static tc_token scan_string(tc_lexer *lx, const char *start, uint32_t line,
                            uint32_t col, tc_token_kind kind, int quote_off) {
    lx->cur += quote_off + 1; /* skip prefix + opening quote */
    while (!at_end(lx) && *lx->cur != '"') {
        if (*lx->cur == '\\' && lx->cur + 1 < lx->end) { lx->cur += 2; continue; }
        if (*lx->cur == '\n' || *lx->cur == '\r') break;      /* a string stays on its line */
        lx->cur++;
    }
    if (at_end(lx) || *lx->cur != '"') {
        tc_token t = make(lx, TC_TOK_ERROR, start, line, col);
        t.num_err = TC_LEX_UNTERMINATED_STRING;
        return t;
    }
    lx->cur++; /* closing quote */
    return make(lx, kind, start, line, col);
}

tc_token tc_lexer_next(tc_lexer *lx) {
    skip_trivia(lx);
    if (lx->open_comment && !lx->comment_reported) {
        lx->comment_reported = 1;
        tc_token t = make(lx, TC_TOK_ERROR, lx->open_comment, lx->open_line, lx->open_col);
        t.len = 2;
        t.num_err = TC_LEX_UNTERMINATED_COMMENT;
        return t;
    }

    const char *start = lx->cur;
    uint32_t line = lx->line;
    uint32_t col = (uint32_t)(start - lx->line_start) + 1;

    if (at_end(lx)) return make(lx, TC_TOK_EOF, start, line, col);

    char c = *lx->cur;

    /* binary string b"..." vs identifier starting with b */
    if (c == 'b' && peek_at(lx, 1) == '"')
        return scan_string(lx, start, line, col, TC_TOK_BINSTR, 1);

    if (is_id_start(c)) return scan_ident(lx, start, line, col);
    if (is_digit(c) || (c == '.' && is_digit(peek_at(lx, 1))))
        return scan_number(lx, start, line, col);
    if (c == '"') return scan_string(lx, start, line, col, TC_TOK_STR, 0);

    lx->cur++; /* consume first operator char; multi-char handled per-case */
    char n1 = peek(lx);

    switch (c) {
        case '(': return make(lx, TC_TOK_LPAREN, start, line, col);
        case ')': return make(lx, TC_TOK_RPAREN, start, line, col);
        case '[': return make(lx, TC_TOK_LBRACKET, start, line, col);
        case ']': return make(lx, TC_TOK_RBRACKET, start, line, col);
        case '{': return make(lx, TC_TOK_LBRACE, start, line, col);
        case '}': return make(lx, TC_TOK_RBRACE, start, line, col);
        case ',': return make(lx, TC_TOK_COMMA, start, line, col);
        case ';': return make(lx, TC_TOK_SEMICOLON, start, line, col);
        case '~': return make(lx, TC_TOK_TILDE, start, line, col);
        case '#': return make(lx, TC_TOK_HASH, start, line, col);
        case '@': return make(lx, TC_TOK_AT, start, line, col);

        case ':':
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_REBIND, start, line, col); }
            return make(lx, TC_TOK_COLON, start, line, col);

        case '.':
            if (n1 == '.' && peek_at(lx, 1) == '.') { lx->cur += 2; return make(lx, TC_TOK_ELLIPSIS, start, line, col); }
            return make(lx, TC_TOK_DOT, start, line, col);

        case '+':
            if (n1 == '+') { lx->cur++; return make(lx, TC_TOK_INC, start, line, col); }
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_PLUS_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_PLUS, start, line, col);

        case '-':
            if (n1 == '-') { lx->cur++; return make(lx, TC_TOK_DEC, start, line, col); }
            if (n1 == '>') { lx->cur++; return make(lx, TC_TOK_ARROW, start, line, col); }
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_MINUS_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_MINUS, start, line, col);

        case '*':
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_STAR_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_STAR, start, line, col);

        case '/':
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_SLASH_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_SLASH, start, line, col);

        case '%':
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_PERCENT_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_PERCENT, start, line, col);

        case '^':
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_CARET_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_CARET, start, line, col);

        case '=':
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_EQ, start, line, col); }
            if (n1 == '>') { lx->cur++; return make(lx, TC_TOK_FATARROW, start, line, col); }
            return make(lx, TC_TOK_ASSIGN, start, line, col);

        case '!':
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_NE, start, line, col); }
            return make(lx, TC_TOK_BANG, start, line, col);

        case '&':
            if (n1 == '&') { lx->cur++; return make(lx, TC_TOK_ANDAND, start, line, col); }
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_AMP_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_AMP, start, line, col);

        case '|':
            if (n1 == '|') { lx->cur++; return make(lx, TC_TOK_OROR, start, line, col); }
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_PIPE_ASSIGN, start, line, col); }
            return make(lx, TC_TOK_PIPE, start, line, col);

        case '?':
            if (n1 == '?') { lx->cur++; return make(lx, TC_TOK_COALESCE, start, line, col); }
            if (n1 == '.') { lx->cur++; return make(lx, TC_TOK_QDOT, start, line, col); }
            return make(lx, TC_TOK_QUESTION, start, line, col);

        case '<':
            if (n1 == '<') {
                lx->cur++;
                if (peek(lx) == '=') { lx->cur++; return make(lx, TC_TOK_SHL_ASSIGN, start, line, col); }
                return make(lx, TC_TOK_SHL, start, line, col);
            }
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_LE, start, line, col); }
            /* `<X` (no space before a type-start) opens a generic arg list */
            if (n1 == '_' || is_alpha(n1) || n1 == '"' || n1 == '{')
                return make(lx, TC_TOK_GENOPEN, start, line, col);
            return make(lx, TC_TOK_LT, start, line, col);

        case '>':
            /* `>>` is NOT a single token (nested-generics close); only `>>=` is. */
            if (n1 == '>' && peek_at(lx, 1) == '=') { lx->cur += 2; return make(lx, TC_TOK_SHR_ASSIGN, start, line, col); }
            if (n1 == '=') { lx->cur++; return make(lx, TC_TOK_GE, start, line, col); }
            return make(lx, TC_TOK_GT, start, line, col);

        default:
            return make(lx, TC_TOK_ERROR, start, line, col);
    }
}
