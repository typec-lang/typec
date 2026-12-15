/**
 * tc_parse.c - Type-C parser. See tc_parse.h.
 */

#include "tc_parse.h"
#include "tc_manifest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tc_lexer.h"

/* ---- diagnostic records ------------------------------------------------ */

static void add_record(tc_arena *arena, tc_diag **list, int *n, int *cap, const tc_diag *d) {
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 4;
        tc_diag *grown = tc_arena_alloc(arena, sizeof(tc_diag) * (size_t)nc);
        if (*n) memcpy(grown, *list, sizeof(tc_diag) * (size_t)*n);
        *list = grown; *cap = nc;
    }
    (*list)[(*n)++] = *d;
}

void tc_module_add_diag(tc_arena *arena, tc_module *m, const tc_diag *d) {
    tc_diag r = *d;
    if (r.path) r.path = tc_arena_strndup(arena, r.path, strlen(r.path));
    add_record(arena, &m->diags, &m->ndiags, &m->diag_cap, &r);
}

static void parse_record(tc_parser *p, tc_rule rule, const tc_token *t, const char *msg) {
    tc_diag d;
    memset(&d, 0, sizeof d);
    d.line = t->line; d.col = t->col; d.rule = rule; d.code = tc_rule_code(rule);
    d.path = p->path ? p->path : "<input>";
    snprintf(d.msg, sizeof d.msg, "parse error: %s (at '%.*s')", msg, (int)t->len, t->start);
    add_record(p->arena, &p->diags, &p->ndiags, &p->diag_cap, &d);
}

static void parse_print(const tc_parser *p) {
    for (int i = 0; !p->quiet && i < p->ndiags; i++) {
        char line[2048];
        tc_diag_format(&p->diags[i], line, sizeof line);
        fputs(line, stderr);
    }
}

/* Source text is UTF-8 throughout: the first invalid sequence is reported. */
static void check_utf8(tc_parser *p, const char *src, size_t len) {
    const unsigned char *s = (const unsigned char *)src;
    uint32_t line = 1, col = 1;
    for (size_t i = 0; i < len; ) {
        unsigned c = s[i];
        size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        uint32_t cp = n == 2 ? c & 0x1F : n == 3 ? c & 0x0F : c & 0x07;
        int ok = n > 0 && i + n <= len;
        for (size_t k = 1; ok && k < n; k++) { ok = (s[i + k] & 0xC0) == 0x80; cp = (cp << 6) | (s[i + k] & 0x3F); }
        if (ok && n > 1) ok = cp >= (n == 2 ? 0x80u : n == 3 ? 0x800u : 0x10000u) && cp <= 0x10FFFF && (cp < 0xD800 || cp > 0xDFFF);
        if (!ok) {
            tc_diag d; memset(&d, 0, sizeof d);
            d.line = line; d.col = col; d.rule = TC_RULE_LEX_INVALID_UTF8; d.code = tc_rule_code(d.rule);
            d.path = p->path ? p->path : "<input>";
            snprintf(d.msg, sizeof d.msg, "parse error: source text is not valid UTF-8");
            add_record(p->arena, &p->diags, &p->ndiags, &p->diag_cap, &d);
            p->errors++;
            return;
        }
        if (c == '\n') { line++; col = 1; } else col++;
        i += n;
    }
}

static int hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static void escape_record(tc_parser *p, const tc_token *t, const char *from, const char *to, tc_rule rule, const char *msg) {
    tc_token at = *t; at.start = from; at.len = (uint32_t)(to - from);
    at.col = t->col + (uint32_t)(from - t->start);
    parse_record(p, rule, &at, msg);
    p->errors++;
}

/* Spec 2.9.9.4, 2.9.9.5: the escapes of a string are `\" \\ \n \r \t \u{…}`, a binary literal
 * adds `\xNN`; `\u{…}` names a Unicode scalar value with one to six hexadecimal digits. */
static void check_escapes(tc_parser *p, const tc_token *t) {
    const char *s = t->start, *e = t->start + t->len;
    int binary = t->kind == TC_TOK_BINSTR;
    for (; s < e; s++) {
        if (*s != '\\' || s + 1 >= e) continue;
        const char *at = s++;
        switch (*s) {
            case '"': case '\\': case 'n': case 'r': case 't': continue;
            case 'x':
                if (binary && s + 2 < e && hex_digit(s[1]) && hex_digit(s[2])) { s += 2; continue; }
                escape_record(p, t, at, s + 1, TC_RULE_LITERAL_UNKNOWN_ESCAPE, binary ? "a \\x escape takes two hexadecimal digits"
                              : "\\x is an escape of binary literals only: write the character as \\u{...}");
                continue;
            case 'u': break;
            default:
                escape_record(p, t, at, s + 1, TC_RULE_LITERAL_UNKNOWN_ESCAPE, "unknown escape: a string takes \\\" \\\\ \\n \\r \\t and \\u{...}");
                continue;
        }
        const char *q = s + 1;
        uint32_t cp = 0; int digits = 0, ok = q < e && *q == '{';
        if (ok) for (q++; q < e && hex_digit(*q); q++, digits++)
            cp = cp * 16 + (uint32_t)(*q <= '9' ? *q - '0' : (*q | 0x20) - 'a' + 10);
        ok = ok && q < e && *q == '}' && digits >= 1 && digits <= 6 && cp <= 0x10FFFF && (cp < 0xD800 || cp > 0xDFFF);
        if (!ok) escape_record(p, t, at, q < e ? q + 1 : e, TC_RULE_LITERAL_BAD_UNICODE_ESCAPE, "a \\u{...} escape names a Unicode scalar value");
        else s = q;
    }
}

/* ---- lexing into a token array ---------------------------------------- */

void tc_parser_init(tc_parser *p, tc_arena *arena, const char *path,
                    const char *src, size_t len) {
    p->arena = arena;
    p->path = path;
    p->pos = 0;
    p->errors = 0;
    p->diags = NULL; p->ndiags = p->diag_cap = 0;
    p->quiet = 0;
    p->uses_shared = 0; p->ns_depth = 0;
    p->bare_const = 0;
    p->opaque_top = 0; p->opaque_top_node = NULL;
    p->opaques = NULL; p->nopaques = 0; p->opaques_cap = 0;
    p->nl_free = 0;
    p->depth = 0; p->too_deep = 0;

    check_utf8(p, src, len);
    if (p->errors) len = 0;                     /* text that is not UTF-8 is not read: the file is empty, its one error stands */
    tc_lexer lx;
    tc_lexer_init(&lx, src, len);

    int cap = 256, n = 0;
    tc_token *buf = malloc(sizeof(tc_token) * cap);
    for (;;) {
        if (n == cap) { cap *= 2; buf = realloc(buf, sizeof(tc_token) * cap); }
        tc_token t = tc_lexer_next(&lx);
        buf[n++] = t;
        if (t.kind == TC_TOK_ERROR) {
            tc_rule rule = t.num_err == TC_LEX_UNTERMINATED_STRING ? TC_RULE_LITERAL_UNTERMINATED_STRING
                         : t.num_err == TC_LEX_UNTERMINATED_COMMENT ? TC_RULE_LEX_UNTERMINATED_COMMENT : TC_RULE_LEX_UNEXPECTED_CHARACTER;
            parse_record(p, rule, &t, t.num_err == TC_LEX_UNTERMINATED_STRING ? "a string ends on its own line"
                                    : t.num_err == TC_LEX_UNTERMINATED_COMMENT ? "this comment is never closed" : "unexpected character");
            p->errors++;
        }
        if (t.kind == TC_TOK_STR || t.kind == TC_TOK_BINSTR) check_escapes(p, &t);
        if (t.kind == TC_TOK_EOF) break;
    }
    tc_token *toks = tc_arena_alloc(arena, sizeof(tc_token) * n);
    memcpy(toks, buf, sizeof(tc_token) * n);
    free(buf);
    p->toks = toks;
    p->ntoks = n;
}

/* ---- token helpers ---------------------------------------------------- */

static tc_token *cur(tc_parser *p)  { return &p->toks[p->pos]; }
static tc_token *nxt(tc_parser *p)  {
    return &p->toks[p->pos + 1 < p->ntoks ? p->pos + 1 : p->ntoks - 1];
}
static int at(tc_parser *p, tc_token_kind k) { return cur(p)->kind == k; }
static tc_token advance(tc_parser *p) {
    tc_token t = *cur(p);
    if (p->pos + 1 < p->ntoks) p->pos++;
    return t;
}
static int match(tc_parser *p, tc_token_kind k) {
    if (at(p, k)) { advance(p); return 1; }
    return 0;
}
/* In type contexts a `<` may be lexed as LT or GENOPEN; accept either. */
static int at_lt_or_gen(tc_parser *p) { return at(p, TC_TOK_LT) || at(p, TC_TOK_GENOPEN); }
static int match_lt_or_gen(tc_parser *p) { return match(p, TC_TOK_LT) || match(p, TC_TOK_GENOPEN); }
static int adjacent(const tc_token *a, const tc_token *b) {
    return b->start == a->start + a->len;
}
/* Spec B.4: a token that can begin an expression and stands first on a new line after a completed
 * expression starts a new statement, except inside parentheses, brackets or a struct literal. */
static int at_line_start(tc_parser *p) {
    return !p->nl_free && p->pos > 0 && cur(p)->line != p->toks[p->pos - 1].line;
}
static int nl_set(tc_parser *p, int v) { int old = p->nl_free; p->nl_free = v; return old; }
static void perror_rule(tc_parser *p, tc_rule rule, const char *msg) {
    if (p->too_deep) return;                       /* the declaration is being skipped: TCE12007 stands alone */
    if (rule == TC_RULE_SYNTAX_INVALID_SOURCE && cur(p)->kind == TC_TOK_SEMICOLON) {
        rule = TC_RULE_SYNTAX_SEMICOLON;
        msg = "a semicolon stands only between the parts of a for header";
    }
    if (rule == TC_RULE_SYNTAX_INVALID_SOURCE && p->pos > 0) {      /* `> >` for a shift, `as ?` for a checked cast */
        const tc_token *prev = &p->toks[p->pos - 1], *t = cur(p);
        if (((prev->kind == TC_TOK_GT && t->kind == TC_TOK_GT) || (prev->kind == TC_KW_AS && t->kind == TC_TOK_QUESTION)) && !adjacent(prev, t)) {
            rule = TC_RULE_SYNTAX_SPLIT_OPERATOR;
            msg = "this operator is written without space or comment inside it";
        }
    }
    if (cur(p)->kind != TC_TOK_ERROR) parse_record(p, rule, cur(p), msg);   /* the lexer's record already stands there */
    p->errors++;
}
static void perror_at(tc_parser *p, const char *msg) { perror_rule(p, TC_RULE_SYNTAX_INVALID_SOURCE, msg); }
static void expect(tc_parser *p, tc_token_kind k, const char *msg) {
    if (!match(p, k)) perror_at(p, msg);
}
/* One more nesting level. Past TC_PARSE_MAX_DEPTH: TCE12007, then the parser jumps to the end of the
 * file so every open level closes at once; tc_parse_module resumes after the declaration. */
static void deeper(tc_parser *p) {
    if (++p->depth <= TC_PARSE_MAX_DEPTH || p->too_deep) return;
    char msg[96];
    snprintf(msg, sizeof msg, "nesting is deeper than %d levels", TC_PARSE_MAX_DEPTH);
    parse_record(p, TC_RULE_SYNTAX_NESTING_DEPTH, cur(p), msg);
    p->errors++;
    p->too_deep = 1;
    p->pos = p->ntoks - 1;
}

/* ---- node constructors ------------------------------------------------ */

static tc_expr *new_expr(tc_parser *p, tc_expr_kind k) {
    tc_expr *e = tc_arena_alloc(p->arena, sizeof(tc_expr));
    memset(e, 0, sizeof(*e));
    e->kind = k;
    e->line = cur(p)->line; e->col = cur(p)->col;
    return e;
}
static tc_type *new_type(tc_parser *p, tc_type_kind_ast k) {
    tc_type *t = tc_arena_alloc(p->arena, sizeof(tc_type));
    memset(t, 0, sizeof(*t));
    t->kind = k;
    t->line = cur(p)->line; t->col = cur(p)->col;
    return t;
}
static tc_expr **copy_exprs(tc_parser *p, tc_expr **tmp, int n) {
    if (!n) return NULL;
    tc_expr **r = tc_arena_alloc(p->arena, sizeof(tc_expr *) * n);
    memcpy(r, tmp, sizeof(tc_expr *) * n);
    return r;
}

/* A list under construction: arena-backed, doubling as it grows. */
static void *list_grow(tc_parser *p, void *a, int n, int *cap, size_t elem) {
    int nc = *cap ? *cap * 2 : 4;
    void *g = tc_arena_alloc(p->arena, elem * (size_t)nc);
    if (n) memcpy(g, a, elem * (size_t)n);
    *cap = nc;
    return g;
}
#define LIST_ROOM(p, a, n, cap) do { if ((n) >= (cap)) (a) = list_grow((p), (a), (n), &(cap), sizeof *(a)); } while (0)
#define LIST_PUSH(p, a, n, cap, v) do { LIST_ROOM(p, a, n, cap); (a)[(n)++] = (v); } while (0)

/* ---- types ------------------------------------------------------------ */

static tc_type *parse_type(tc_parser *p);
static tc_type *parse_rettype(tc_parser *p);
static int take_bare_const(tc_parser *p) { int b = p->bare_const; p->bare_const = 0; return b; }
static tc_expr *parse_expr_(tc_parser *p);
static tc_expr *parse_select_expr(tc_parser *p);
static void     parse_generics(tc_parser *p, tc_generic **out, int *nout);
static void     parse_params(tc_parser *p, tc_param **out, int *nout, int *rest_bad);
static tc_token_kind after_param_name(tc_parser *p) {
    if (nxt(p)->kind == TC_TOK_STAR && p->pos + 2 < p->ntoks) return p->toks[p->pos + 2].kind;
    return nxt(p)->kind;
}

static void take_param_name(tc_parser *p, tc_param *pr) {
    tc_token name = advance(p);
    pr->name = name.start;
    pr->namelen = (int)name.len;
    if (at(p, TC_TOK_STAR)) {
        tc_token star = advance(p);
        tc_diag d = { 0 };
        d.line = star.line; d.col = star.col;
        d.rule = TC_RULE_STYLE_FLOW_MARK; d.code = tc_rule_code(d.rule); d.warn = tc_rule_is_warning(d.rule);
        d.path = p->path ? p->path : "<input>";
        snprintf(d.msg, sizeof d.msg, pr->flows ? "redundant trailing '*'. Write '*%.*s' instead" :
                 "place '*' before the parameter name. Write '*%.*s' instead", pr->namelen, pr->name);
        add_record(p->arena, &p->diags, &p->ndiags, &p->diag_cap, &d);
        pr->flows = 1;
    }
}

static void     parse_param_one(tc_parser *p, tc_param *pr);
static tc_stmt *parse_block(tc_parser *p);
static tc_decl *parse_decl(tc_parser *p);
static tc_stmt *new_stmt(tc_parser *p, tc_stmt_kind k);
static void     parse_vardecls(tc_parser *p, tc_vardecl **out, int *nout);

/* A keyword that leads a (NAME-shaped) type: a primitive, `Self`, or one of the
 * generic builtins (`channel<T>`, `process<…>`, …). Struct/variant/enum/
 * interface/class/impl/opaque type-introducers are handled separately (TODO). */
static int is_prim_type_kw(tc_token_kind k) {
    switch (k) {
        case TC_KW_INT: case TC_KW_UINT: case TC_KW_BYTE: case TC_KW_F32:
        case TC_KW_F64: case TC_KW_BOOL: case TC_KW_STRING: case TC_KW_VOID:
        case TC_KW_NEVER: case TC_KW_NULL_: case TC_KW_SELF:
        case TC_KW_CHANNEL: case TC_KW_SENDER: case TC_KW_RECEIVER: case TC_KW_INBOX:
        case TC_KW_PROCESS:
            return 1;
        default: return 0;
    }
}

static int reserved_as_name(tc_parser *p, const char *msg) {
    if (cur(p)->kind <= TC_KW__FIRST) return 0;
    perror_at(p, msg);
    return 1;
}

static int at_word(tc_parser *p, const char *w, int wl) {
    return TC_TOK_IS_WORD(cur(p)->kind) && (int)cur(p)->len == wl && memcmp(cur(p)->start, w, (size_t)wl) == 0;
}

/* ---- type introducers ------------------------------------------------- */

/* `name : type` (, …)* — struct fields and variant-constructor params */
static tc_field *parse_field_list(tc_parser *p, int *nout, tc_expr **default_at) {
    tc_field *tmp = NULL; int n = 0, cap = 0;
    if (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_RPAREN)) {
        do {
            tc_field f; memset(&f, 0, sizeof(f));
            f.line = cur(p)->line; f.col = cur(p)->col;
            if (!default_at && match(p, TC_TOK_AT)) f.is_override = 1;
            if (at(p, TC_TOK_IDENT)) { f.name = cur(p)->start; f.namelen = (int)cur(p)->len; advance(p); }
            else break;
            expect(p, TC_TOK_COLON, "expected ':' in field");
            f.type = parse_type(p);
            if (default_at && match(p, TC_TOK_ASSIGN)) { tc_expr *d = parse_expr_(p); if (!*default_at) *default_at = d; }
            LIST_PUSH(p, tmp, n, cap, f);
        } while (match(p, TC_TOK_COMMA) && !at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_RPAREN));
    }
    *nout = n; return tmp;
}

static tc_type *parse_struct_type(tc_parser *p) {
    tc_type *t = new_type(p, TC_T_STRUCT);
    match(p, TC_KW_STRUCT);                    /* keyword optional */
    expect(p, TC_TOK_LBRACE, "expected '{' in struct type");
    t->fields = parse_field_list(p, &t->nfields, NULL);
    expect(p, TC_TOK_RBRACE, "expected '}' to close struct");
    return t;
}

static tc_type *parse_variant_type(tc_parser *p) {
    tc_type *t = new_type(p, TC_T_VARIANT);
    advance(p);
    expect(p, TC_TOK_LBRACE, "expected '{' in variant type");
    tc_vctor *tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        tc_vctor c; memset(&c, 0, sizeof(c));
        if (at(p, TC_TOK_IDENT) || reserved_as_name(p, "a reserved word cannot name a variant constructor"))
            { c.name = cur(p)->start; c.namelen = (int)cur(p)->len; advance(p); }
        else { perror_at(p, "expected a variant constructor name"); advance(p); continue; }
        if (match(p, TC_TOK_LPAREN)) {
            c.params = parse_field_list(p, &c.nparams, &c.default_at);
            expect(p, TC_TOK_RPAREN, "expected ')' after constructor params");
        }
        LIST_PUSH(p, tmp, n, cap, c);
        if (!match(p, TC_TOK_COMMA)) break;
        if (p->pos == before) advance(p);
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close variant");
    t->ctors = tmp; t->nctors = n;
    return t;
}

static tc_type *parse_enum_type(tc_parser *p) {
    tc_type *t = new_type(p, TC_T_ENUM);
    advance(p);
    if (match(p, TC_KW_AS)) {
        tc_token_kind k = cur(p)->kind;
        if (at(p, TC_TOK_LBRACE)) perror_at(p, "expected a backing type after 'as'");
        else {
            t->enum_as = parse_type(p);
            if ((k == TC_KW_INT || k == TC_KW_UINT || k == TC_KW_BYTE) && t->enum_as->kind == TC_T_NAME && !t->enum_as->ngargs) t->enc = k;
        }
    }
    expect(p, TC_TOK_LBRACE, "expected '{' in enum");
    tc_enumcase *tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        tc_enumcase e; memset(&e, 0, sizeof(e));
        e.line = cur(p)->line; e.col = cur(p)->col;
        if (at(p, TC_TOK_IDENT)) { e.name = cur(p)->start; e.namelen = (int)cur(p)->len; advance(p); }
        else { perror_at(p, "expected an enum case name"); advance(p); continue; }
        if (match(p, TC_TOK_ASSIGN)) {
            e.value = parse_expr_(p);
            const tc_expr *lit = e.value && e.value->kind == TC_E_UNARY && e.value->op == TC_TOK_MINUS ? e.value->a : e.value;
            if (lit && lit->kind != TC_E_INT)           /* spec 3.1.13: an integer literal, possibly negative */
                perror_at(p, "enum case value must be an integer literal");
        }
        LIST_PUSH(p, tmp, n, cap, e);
        if (!match(p, TC_TOK_COMMA)) break;
        if (p->pos == before) advance(p);
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close enum");
    t->ecases = tmp; t->necases = n;
    return t;
}

static tc_type *parse_strenum_type(tc_parser *p) {
    tc_type *t = new_type(p, TC_T_STRENUM);
    const char **s = NULL; int *sl = NULL; int n = 0, scap = 0, slcap = 0;
    LIST_ROOM(p, s, n, scap); LIST_ROOM(p, sl, n, slcap);
    s[n] = cur(p)->start; sl[n] = (int)cur(p)->len; n++; advance(p);
    while (at(p, TC_TOK_PIPE) && nxt(p)->kind == TC_TOK_STR) {
        advance(p);
        int seen = 0;                                  /* a repeated string is one member (spec 3.1.14) */
        for (int i = 0; i < n && !seen; i++) seen = sl[i] == (int)cur(p)->len && memcmp(s[i], cur(p)->start, cur(p)->len) == 0;
        if (!seen) { LIST_ROOM(p, s, n, scap); LIST_ROOM(p, sl, n, slcap); s[n] = cur(p)->start; sl[n] = (int)cur(p)->len; n++; }
        advance(p);
    }
    t->senum = s; t->senumlens = sl; t->nsenum = n;
    return t;
}

static tc_type *parse_opaque_type(tc_parser *p) {
    tc_type *t = new_type(p, TC_T_OPAQUE);
    advance(p);
    if (match_lt_or_gen(p)) {
        if (at(p, TC_TOK_IDENT)) {
            t->is_ptr = 1;
            t->opaque_bad_word = !at_word(p, "ptr", 3);
            advance(p);
        }
        expect(p, TC_TOK_GT, "expected '>' after opaque<ptr>");
    }
    if (p->opaque_top) { t->opaque_named = 1; p->opaque_top = 0; p->opaque_top_node = t; }
    if (p->nopaques == p->opaques_cap) {
        p->opaques_cap = p->opaques_cap ? p->opaques_cap * 2 : 8;
        p->opaques = realloc(p->opaques, sizeof *p->opaques * (size_t)p->opaques_cap);
    }
    p->opaques[p->nopaques++] = t;
    return t;
}

/* super-type list, up to `{` or impl's `(` */
static void parse_supers(tc_parser *p, tc_type ***out, int *nout) {
    tc_type **tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_LBRACE) && !at(p, TC_TOK_LPAREN) && !at(p, TC_TOK_EOF)) {
        LIST_PUSH(p, tmp, n, cap, parse_type(p));
        if (!match(p, TC_TOK_COMMA)) break;
    }
    if (n) *out = tmp;
    *nout = n;
}

/* method name (IDENT or operator), skipping `|` aliases */
/* One name of a method declaration: an identifier, `()`, an index operator (`[]`, `[-]`, `[]=`),
 * or any other operator token. Advances past it and reports the source span. */
static void parse_one_method_name(tc_parser *p, const char **name, int *len) {
    tc_token *t = cur(p);
    *name = t->start; *len = (int)t->len;
    if (at(p, TC_TOK_IDENT)) { advance(p); return; }
    if (at(p, TC_TOK_LPAREN) && nxt(p)->kind == TC_TOK_RPAREN) { advance(p); advance(p); *len = 2; return; }
    if (at(p, TC_TOK_GT) && nxt(p)->kind == TC_TOK_GT && adjacent(t, nxt(p))) {   /* `>>`: the lexer gives two `>` (nested generic closers) */
        advance(p); advance(p); *len = 2; return;
    }
    if (at(p, TC_TOK_LBRACKET)) {
        const char *s = t->start; advance(p);
        if (at(p, TC_TOK_MINUS)) advance(p);
        if (at(p, TC_TOK_RBRACKET)) advance(p);
        if (at(p, TC_TOK_ASSIGN)) advance(p);
        /* span the CONSUMED tokens, not "up to the next token's start": the latter swallowed any
         * whitespace before the parameter list, so `fn [] (i: uint)` was named "[] " (3 chars)
         * while `fn [](i: uint)` was named "[]" (2). Two spellings of one operator produced two
         * different names, so a class spelled one way never satisfied an interface spelled the
         * other — name_eq compares lengths first. Whitespace must not be part of a method's name. */
        const tc_token *last = &p->toks[p->pos - 1];
        *name = s; *len = (int)((last->start + last->len) - s);
        return;
    }
    advance(p);
}

/* `fn get | [](…)` declares ONE method under SEVERAL names. The extra names used to be parsed and
 * thrown away, so the method existed only as `get` and the class did not satisfy an interface
 * requiring `[]` — which the reference accepts. */
static void parse_method_name(tc_parser *p, tc_method *m, int extern_header) {
    if (extern_header && !TC_TOK_IS_WORD(cur(p)->kind)) perror_at(p, "extern function name must be an identifier");
    int named = at(p, TC_TOK_IDENT);
    parse_one_method_name(p, &m->name, &m->namelen);
    if (!extern_header && named && match(p, TC_TOK_STAR)) m->flows_self = 1;
    struct { const char *name; int namelen; } tmp[8]; int n = 0;
    while (at(p, TC_TOK_PIPE)) {
        if (extern_header) perror_at(p, "extern functions cannot declare method aliases");
        advance(p);
        const char *an = NULL; int al = 0;
        parse_one_method_name(p, &an, &al);
        if (n < 8 && an && al > 0) { tmp[n].name = an; tmp[n].namelen = al; n++; }
    }
    if (n) {
        m->alts = tc_arena_alloc(p->arena, sizeof(*m->alts) * (size_t)n);
        memcpy(m->alts, tmp, sizeof(*m->alts) * (size_t)n);
    }
    m->nalts = n;
}

static int parse_method(tc_parser *p, tc_method *m, int extern_header) {
    if (!extern_header) {
        if (at(p, TC_TOK_IDENT) && cur(p)->len == 4 && !memcmp(cur(p)->start, "pure", 4) && nxt(p)->kind == TC_KW_FN) {
            perror_at(p, "methods are read-only by default, remove 'pure'"); advance(p);
        }
        if (m->is_static && at(p, TC_KW_MUT)) perror_at(p, "a static method has no receiver to mutate");
        m->is_pure = !match(p, TC_KW_MUT) && !m->is_static;
    }
    if (!at(p, TC_KW_FN) && !at(p, TC_KW_CFN)) return 0;
    m->line = cur(p)->line; m->col = cur(p)->col;
    m->is_cfn = at(p, TC_KW_CFN);
    if (extern_header && m->is_cfn) perror_at(p, "extern functions must use 'fn'");
    advance(p);
    if (!extern_header && at(p, TC_TOK_STAR)) {
        tc_token_kind next = nxt(p)->kind;
        int call_op = next == TC_TOK_LPAREN && p->pos + 3 < p->ntoks &&
                      p->toks[p->pos + 2].kind == TC_TOK_RPAREN && p->toks[p->pos + 3].kind == TC_TOK_LPAREN;
        int generic = next == TC_TOK_GENOPEN || (next == TC_TOK_LT && p->pos + 2 < p->ntoks &&
                      p->toks[p->pos + 2].kind == TC_TOK_IDENT);
        int alias = next == TC_TOK_PIPE && p->pos + 2 < p->ntoks && p->toks[p->pos + 2].kind != TC_TOK_LPAREN;
        if ((!generic && next != TC_TOK_LPAREN && !alias) || call_op) {
            tc_token mark = advance(p);
            if (at(p, TC_TOK_STAR) && !strchr(" \t\r\n\v\f", mark.start[mark.len]))
                perror_at(p, "separate the flow mark from multiplication with a space as in 'fn * *('");
            m->flows_self = 1;
        }
    }
    parse_method_name(p, m, extern_header);
    if (m->is_static && m->flows_self) perror_at(p, "a static method has no receiver to expose");
    if (extern_header && at_lt_or_gen(p)) perror_at(p, "extern functions cannot be generic");
    parse_generics(p, &m->generics, &m->ngenerics);
    m->opcons = p->gen_opcons; m->nopcons = p->gen_nopcons;
    parse_params(p, &m->params, &m->nparams, &m->rest_bad);
    if (match(p, TC_TOK_ARROW)) { m->ret = parse_rettype(p); m->ret_const = take_bare_const(p); }
    if (extern_header && (at(p, TC_TOK_ASSIGN) || at(p, TC_TOK_LBRACE)))
        perror_at(p, "extern functions cannot have a body");
    if (match(p, TC_TOK_ASSIGN)) m->body_expr = parse_expr_(p);   /* an interface's body is parsed too: the checker reports it */
    else if (at(p, TC_TOK_LBRACE)) m->body_block = parse_block(p);
    return 1;
}

static void parse_class_attrs(tc_parser *p, tc_attr **list, int *pn, int *cap);

/* A token that starts no member of a type body: reported, then passed unless a member may start at it. */
static void not_a_member(tc_parser *p, const char *msg) {
    perror_at(p, msg);
    tc_token_kind k = cur(p)->kind;
    if (k != TC_TOK_RBRACE && k != TC_TOK_EOF && k != TC_KW_LET && k != TC_KW_FN && k != TC_KW_CFN && k != TC_KW_IMPL &&
        k != TC_KW_STATIC && k != TC_KW_LOCAL && k != TC_KW_OVERRIDE && k != TC_KW_MUT) advance(p);
}

static tc_type *parse_interface_type(tc_parser *p) {
    tc_type *t = new_type(p, TC_T_INTERFACE);
    advance(p);
    parse_supers(p, &t->supers, &t->nsupers);
    expect(p, TC_TOK_LBRACE, "expected '{' in interface");
    tc_method *tmp = NULL; int n = 0, cap = 0;
    tc_attr *atmp = NULL; int an = 0, acap = 0;    /* fields and `static` are kept for the checker to reject */
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        if (at(p, TC_KW_LET)) { parse_class_attrs(p, &atmp, &an, &acap); continue; }
        tc_method m; memset(&m, 0, sizeof(m));
        m.is_static = match(p, TC_KW_STATIC);
        if (parse_method(p, &m, 0)) { LIST_PUSH(p, tmp, n, cap, m); match(p, TC_TOK_COMMA); }
        else not_a_member(p, "expected a method header in interface");
        if (p->pos == before) advance(p);
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close interface");
    if (an) { t->attrs = atmp; t->nattrs = an; }
    t->methods = tmp; t->nmethods = n;
    return t;
}

static void parse_class_attrs(tc_parser *p, tc_attr **list, int *pn, int *cap) {
    advance(p);                                /* let */
    do {
        tc_attr a; memset(&a, 0, sizeof(a));
        a.is_local = match(p, TC_KW_LOCAL);
        a.is_static = match(p, TC_KW_STATIC);
        a.is_const = match(p, TC_KW_CONST);
        a.line = cur(p)->line; a.col = cur(p)->col;
        if (at(p, TC_TOK_IDENT)) { a.name = cur(p)->start; a.namelen = (int)cur(p)->len; advance(p); }
        else {
            perror_at(p, cur(p)->kind > TC_KW__FIRST ? "a reserved word cannot name an attribute" : "expected an attribute name");
            break;
        }
        if (match(p, TC_TOK_COLON)) a.type = parse_type(p);
        if (match(p, TC_TOK_ASSIGN)) a.init = parse_expr_(p);
        LIST_PUSH(p, *list, *pn, *cap, a);
    } while (match(p, TC_TOK_COMMA));
}

static tc_type *parse_class_or_impl(tc_parser *p, tc_type_kind_ast kind) {
    tc_type *t = new_type(p, kind);
    advance(p);
    parse_supers(p, &t->supers, &t->nsupers);
    if (kind == TC_T_IMPL && at(p, TC_TOK_LBRACE)) {     /* `impl {requirement} { body }`: a `{…}` requirement (vs the body) iff another `{` follows */
        int depth = 0, sc = p->pos;
        for (; sc < p->ntoks; sc++) {
            if (p->toks[sc].kind == TC_TOK_LBRACE) depth++;
            else if (p->toks[sc].kind == TC_TOK_RBRACE && --depth == 0) break;
        }
        if (sc + 1 < p->ntoks && p->toks[sc + 1].kind == TC_TOK_LBRACE) {   /* the first `{…}` is the requirement */
            tc_type *req = parse_struct_type(p);
            int tot = t->nsupers + 1;
            tc_type **sup = tc_arena_alloc(p->arena, sizeof(tc_type *) * tot);
            for (int i = 0; i < t->nsupers; i++) sup[i] = t->supers[i];
            sup[t->nsupers] = req; t->supers = sup; t->nsupers = tot;
        }
    }
    if (kind == TC_T_IMPL && match(p, TC_TOK_LPAREN)) {  /* impl required attrs */
        tc_attr *atmp = NULL; int an = 0, acap = 0;
        if (!at(p, TC_TOK_RPAREN)) {
            do {
                tc_attr a; memset(&a, 0, sizeof(a));
                a.is_static = match(p, TC_KW_STATIC);
                a.is_const = match(p, TC_KW_CONST);
                a.line = cur(p)->line; a.col = cur(p)->col;
                if (at(p, TC_TOK_IDENT)) { a.name = cur(p)->start; a.namelen = (int)cur(p)->len; advance(p); }
                else { perror_at(p, "expected the name of a required attribute"); break; }
                if (match(p, TC_TOK_COLON)) a.type = parse_type(p);
                LIST_PUSH(p, atmp, an, acap, a);
            } while (match(p, TC_TOK_COMMA));
        }
        expect(p, TC_TOK_RPAREN, "expected ')' after impl attributes");
        if (an) { t->attrs = atmp; t->nattrs = an; }
    }
    expect(p, TC_TOK_LBRACE, "expected '{' in class/impl");
    tc_method *mtmp = NULL; int mn = 0, mcap = 0;
    tc_attr *catmp = NULL; int can = 0, cacap = 0;
    tc_type **itmp = NULL; int in = 0, icap = 0;   /* reused `impl X(...)` bundles → searched like supers */
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        if (at(p, TC_KW_LET)) {
            if (kind == TC_T_IMPL) perror_at(p, "an implementation holds methods only: declare a required attribute in its header - 'impl (name: T) { ... }'");
            parse_class_attrs(p, &catmp, &can, &cacap);
        } else if (at(p, TC_KW_STATIC) && nxt(p)->kind == TC_KW_LET) {
            /* attribute modifiers go AFTER `let` (`let static x: T`), as in the reference
             * grammar; `static let` used to mis-parse into an instance field */
            perror_at(p, "attribute modifiers follow 'let' - write 'let static <name>: T', not 'static let'");
            advance(p);                                    /* drop `static`, then parse the attrs */
            parse_class_attrs(p, &catmp, &can, &cacap);
        } else if (at(p, TC_KW_STATIC) && nxt(p)->kind == TC_TOK_LBRACE) {
            advance(p); { tc_stmt *blk = parse_block(p);    /* class-level `static { … }` (checked: TCE33008, TCE196) */
                if (!t->static_block) t->static_block = blk;
                if (t->n_static_blocks < 8) t->static_blocks[t->n_static_blocks++] = blk; }
        } else if (at(p, TC_KW_IMPL)) {
            advance(p);
            tc_type *ir = parse_type(p); LIST_PUSH(p, itmp, in, icap, ir);   /* impl composition */
            if (match(p, TC_TOK_LPAREN)) {                /* `impl X(f1, f2)` — positional class-field bindings for X's attrs */
                const char **bn = NULL; int *bl = NULL; int nb2 = 0, bncap = 0, blcap = 0;
                if (!at(p, TC_TOK_RPAREN)) {
                    do {
                        if (at(p, TC_TOK_IDENT)) {
                            LIST_ROOM(p, bn, nb2, bncap); LIST_ROOM(p, bl, nb2, blcap);
                            bn[nb2] = cur(p)->start; bl[nb2] = (int)cur(p)->len; nb2++; advance(p);
                        }
                        else break;
                    } while (match(p, TC_TOK_COMMA));
                }
                expect(p, TC_TOK_RPAREN, "expected ')'");
                if (ir && nb2 > 0) {
                    ir->implb = bn; ir->implblens = bl;
                    ir->nimplb = nb2;
                }
            }
        } else {
            tc_method m; memset(&m, 0, sizeof(m));
            m.is_override = match(p, TC_KW_OVERRIDE);
            m.is_local = match(p, TC_KW_LOCAL);
            m.is_static = match(p, TC_KW_STATIC);
            if (parse_method(p, &m, 0)) { LIST_PUSH(p, mtmp, mn, mcap, m); match(p, TC_TOK_COMMA); }
            else not_a_member(p, kind == TC_T_IMPL ? "expected a method in impl" : "expected a class member: 'let', 'fn', 'impl' or 'static { ... }'");
        }
        if (p->pos == before) advance(p);
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close class/impl");
    if (mn) { t->methods = mtmp; t->nmethods = mn; }
    if (in) {                                      /* append reused impl bundles to the supers list */
        int tot = t->nsupers + in;
        tc_type **sup = tc_arena_alloc(p->arena, sizeof(tc_type *) * tot);
        for (int i = 0; i < t->nsupers; i++) sup[i] = t->supers[i];
        for (int i = 0; i < in; i++) sup[t->nsupers + i] = itmp[i];
        t->supers = sup; t->nsupers = tot; t->n_impl_supers = in;
    }
    if (kind == TC_T_CLASS && can) { t->attrs = catmp; t->nattrs = can; }
    return t;
}

static tc_type *parse_prime_type(tc_parser *p) {
    tc_token *t = cur(p);

    if (t->kind == TC_KW_CONST) {
        tc_type *c = new_type(p, TC_T_CONST);
        advance(p);
        int d0 = p->depth;
        deeper(p);
        c->of = parse_prime_type(p);
        p->depth = d0;
        return c;
    }
    switch (t->kind) {
        case TC_KW_STRUCT:    return parse_struct_type(p);
        case TC_TOK_LBRACE:   return parse_struct_type(p);   /* anonymous `{ … }` */
        case TC_KW_ENUM:      return parse_enum_type(p);
        case TC_KW_INTERFACE: return parse_interface_type(p);
        case TC_KW_CLASS:     return parse_class_or_impl(p, TC_T_CLASS);
        case TC_KW_IMPL:      return parse_class_or_impl(p, TC_T_IMPL);
        case TC_KW_OPAQUE:    return parse_opaque_type(p);
        case TC_TOK_STR:      return parse_strenum_type(p);
        default: break;
    }
    if (at_word(p, "variant", 7) && nxt(p)->kind == TC_TOK_LBRACE) return parse_variant_type(p);

    if (at(p, TC_TOK_LPAREN)) {
        advance(p);
        tc_type *first = parse_type(p);
        if (at(p, TC_TOK_COMMA)) {           /* tuple */
            tc_type **tmp = NULL; int n = 0, cap = 0;
            LIST_PUSH(p, tmp, n, cap, first);
            while (match(p, TC_TOK_COMMA)) LIST_PUSH(p, tmp, n, cap, parse_type(p));
            expect(p, TC_TOK_RPAREN, "expected ')' to close tuple type");
            tc_type *ty = new_type(p, TC_T_TUPLE);
            if (first) { ty->line = first->line; ty->col = first->col; }   /* anchored at its first element, as a join is */
            ty->list = tmp; ty->nlist = n;
            return ty;
        }
        expect(p, TC_TOK_RPAREN, "expected ')' to close grouped type");
        return first;                        /* grouped */
    }

    if (at(p, TC_KW_FN) || at(p, TC_KW_CFN) || at(p, TC_KW_CORO)) {
        int is_cfn = at(p, TC_KW_CFN), is_coro = at(p, TC_KW_CORO);
        advance(p);
        tc_type *ty = new_type(p, TC_T_FN);
        ty->is_cfn = is_cfn; ty->is_coro = is_coro;
        expect(p, TC_TOK_LPAREN, "expected '(' in function type");
        tc_type **tmp = NULL; tc_param *params = NULL; int n = 0, cap = 0, pcap = 0;
        if (!at(p, TC_TOK_RPAREN)) {
            do {
                tc_param pr = {0};
                if (at(p, TC_TOK_ELLIPSIS) && nxt(p)->kind == TC_TOK_LPAREN) {   /* a rest group: read past it, the checker refuses it */
                    advance(p); advance(p);
                    ty->rest_bad = 1;
                    if (!at(p, TC_TOK_RPAREN)) do { tc_param skip; parse_param_one(p, &skip); } while (match(p, TC_TOK_COMMA));
                    expect(p, TC_TOK_RPAREN, "expected ')' to close the rest group");
                    continue;
                }
                pr.is_mut = match(p, TC_KW_MUT);
                pr.flows = match(p, TC_TOK_STAR);
                if (at(p, TC_TOK_IDENT) && after_param_name(p) == TC_TOK_COLON) {
                    take_param_name(p, &pr);
                    advance(p);
                }
                pr.type = parse_type(p);
                LIST_ROOM(p, params, n, pcap); params[n] = pr;
                LIST_PUSH(p, tmp, n, cap, pr.type);
            } while (match(p, TC_TOK_COMMA));
        }
        expect(p, TC_TOK_RPAREN, "expected ')' in function type");
        ty->list = tmp; ty->nlist = n;
        if (n) ty->fn_params = params;
        if (match(p, TC_TOK_ARROW)) { ty->ret = parse_rettype(p); ty->ret_const = take_bare_const(p); }
        return ty;
    }

    if (at(p, TC_TOK_IDENT) || is_prim_type_kw(t->kind) || t->kind == TC_KW_SHARED) {
        tc_type *ty = new_type(p, TC_T_NAME);
        const char *start = t->start;
        const char *end = t->start + t->len;
        int is_shared = t->kind == TC_KW_SHARED;           /* `shared<T>` names the stdlib class Shared<T> */
        advance(p);
        while (!is_shared && at(p, TC_TOK_DOT)) {          /* dotted path */
            advance(p);
            if (at(p, TC_TOK_IDENT)) { end = cur(p)->start + cur(p)->len; advance(p); }
            else { perror_at(p, "expected identifier after '.' in type"); break; }
        }
        ty->name = start; ty->namelen = (int)(end - start);
        if (is_shared) { ty->name = tc_kw_shared_type; ty->namelen = 6; p->uses_shared = 1; }
        if (at_lt_or_gen(p)) {                             /* generic args */
            advance(p);
            tc_type **tmp = NULL; int n = 0, cap = 0;
            do LIST_PUSH(p, tmp, n, cap, parse_type(p)); while (match(p, TC_TOK_COMMA));
            expect(p, TC_TOK_GT, "expected '>' to close generic arguments");
            ty->gargs = tmp; ty->ngargs = n;
        }
        return ty;
    }

    perror_at(p, "expected a type");
    tc_type *ty = new_type(p, TC_T_ERROR);
    advance(p);
    return ty;
}

/* postfix `[]` (array) and `?` (nullable), same precedence, left-to-right */
static tc_type *parse_postfix_type(tc_parser *p) {
    tc_type *ty = parse_prime_type(p);
    int d0 = p->depth;
    for (;;) {
        deeper(p);
        if (at(p, TC_TOK_LBRACKET) && nxt(p)->kind == TC_TOK_RBRACKET) {
            advance(p); advance(p);
            tc_type *a = new_type(p, TC_T_ARRAY); a->of = ty; ty = a;
        } else if (at(p, TC_TOK_QUESTION)) {
            advance(p);
            tc_type *a = new_type(p, TC_T_NULLABLE); a->of = ty; ty = a;
        } else if (at(p, TC_TOK_COALESCE)) {             /* `T??`: two nullables, for the checker to report */
            advance(p);
            tc_type *a = new_type(p, TC_T_NULLABLE); a->of = ty; a->line = ty->line; a->col = ty->col;
            tc_type *b = new_type(p, TC_T_NULLABLE); b->of = a; ty = b;
        } else break;
        if (ty->of) { ty->line = ty->of->line; ty->col = ty->of->col; }   /* a postfix type starts where its operand does */
    }
    p->depth = d0;
    return ty;
}

static tc_type *parse_join_type(tc_parser *p) {
    tc_type *t = parse_postfix_type(p);
    if (at(p, TC_TOK_AMP)) {
        tc_type **tmp = NULL; int n = 0, cap = 0; LIST_PUSH(p, tmp, n, cap, t); t->join_operand = 1;
        while (match(p, TC_TOK_AMP)) { tc_type *o = parse_postfix_type(p); o->join_operand = 1; LIST_PUSH(p, tmp, n, cap, o); }
        tc_type *j = new_type(p, TC_T_JOIN);
        j->line = t->line; j->col = t->col;   /* anchor at the join's FIRST operand; new_type would take
                                               * the token after the last one — the next declaration
                                               * entirely */
        j->list = tmp; j->nlist = n;
        return j;
    }
    return t;
}

static tc_type *parse_union_type(tc_parser *p) {
    tc_type *t = parse_join_type(p);
    if (at(p, TC_TOK_PIPE)) {
        tc_type **tmp = NULL; int n = 0, cap = 0; LIST_PUSH(p, tmp, n, cap, t);
        while (match(p, TC_TOK_PIPE)) LIST_PUSH(p, tmp, n, cap, parse_join_type(p));
        tc_type *u = new_type(p, TC_T_UNION);
        u->line = t->line; u->col = t->col;   /* anchored at the first alternative, as a join is */
        u->list = tmp; u->nlist = n;
        return u;
    }
    return t;
}

static tc_type *parse_type(tc_parser *p) {
    int d0 = p->depth;
    deeper(p);
    tc_type *t = parse_union_type(p);
    p->depth = d0;
    return t;
}

/* `-> const` with no type after it: the result is inferred, then made read-only. */
static int at_bare_const(tc_parser *p) {
    if (!at(p, TC_KW_CONST)) return 0;
    tc_token *n = nxt(p);
    return n->line != cur(p)->line || n->kind == TC_TOK_ASSIGN || n->kind == TC_TOK_LBRACE ||
           n->kind == TC_TOK_RBRACE || n->kind == TC_TOK_RPAREN || n->kind == TC_TOK_COMMA ||
           n->kind == TC_TOK_EOF;
}

/* return-type position additionally allows a type guard `param is type` */
static tc_type *parse_plain_return(tc_parser *p) {
    if (at_bare_const(p)) { advance(p); p->bare_const = 1; return NULL; }
    if (at(p, TC_TOK_IDENT) && nxt(p)->kind == TC_KW_IS) {
        tc_type *t = new_type(p, TC_T_GUARD);
        t->name = cur(p)->start; t->namelen = (int)cur(p)->len; advance(p);
        advance(p);                               /* is */
        t->of = parse_type(p);
        return t;
    }
    return parse_type(p);
}

static tc_type *parse_rettype(tc_parser *p) {
    int fresh = match(p, TC_KW_NEW);
    tc_type *t = parse_plain_return(p);
    if (fresh) {
        if (!t || t->kind == TC_T_GUARD) perror_at(p, "'new' requires an explicit result type");
        else t->returns_new = 1;
    }
    return t;
}

/* ---- expressions ------------------------------------------------------ */

static tc_expr *parse_expr_(tc_parser *p);

static tc_expr *parse_atom(tc_parser *p) {
    tc_token *t = cur(p);
    switch (t->kind) {
        case TC_TOK_INT:    { tc_expr *e = new_expr(p, TC_E_INT);    e->tok = advance(p);
                              return e; }
        case TC_TOK_FLOAT: { tc_expr *e = new_expr(p, TC_E_FLOAT); e->tok = advance(p);
                              return e; }
        case TC_TOK_DOUBLE: { tc_expr *e = new_expr(p, TC_E_DOUBLE); e->tok = advance(p);
                              return e; }
        case TC_TOK_STR:    { tc_expr *e = new_expr(p, TC_E_STR);    e->tok = advance(p); return e; }
        case TC_TOK_BINSTR: { tc_expr *e = new_expr(p, TC_E_BINSTR); e->tok = advance(p); return e; }
        case TC_KW_TRUE: case TC_KW_FALSE: { tc_expr *e = new_expr(p, TC_E_BOOL); e->tok = advance(p); return e; }
        case TC_KW_NULL_:       { tc_expr *e = new_expr(p, TC_E_NULL);        advance(p); return e; }
        case TC_KW_THIS:        { tc_expr *e = new_expr(p, TC_E_THIS);        advance(p); return e; }
        case TC_KW_CONST:       { advance(p); int d0 = p->depth; deeper(p); tc_expr *e = parse_atom(p); p->depth = d0; e->const_mark = 1; return e; }
        case TC_TOK_WILDCARD:   { tc_expr *e = new_expr(p, TC_E_WILDCARD);    advance(p); return e; }
        case TC_KW_UNREACHABLE: { tc_expr *e = new_expr(p, TC_E_UNREACHABLE); advance(p); return e; }

        case TC_TOK_IDENT: {
            tc_expr *e = new_expr(p, TC_E_IDENT);
            e->name = t->start; e->namelen = (int)t->len;
            advance(p);
            return e;
        }

        case TC_TOK_LPAREN: {
            uint32_t lpline = cur(p)->line; uint32_t lpcol = cur(p)->col;   /* the `(` position, not the post-`)` token */
            advance(p);
            int nl = nl_set(p, 1);
            tc_expr *first = parse_expr_(p);
            if (at(p, TC_TOK_COMMA)) {                 /* tuple */
                tc_expr **tmp = NULL; int n = 0, cap = 0; LIST_PUSH(p, tmp, n, cap, first);
                while (match(p, TC_TOK_COMMA)) LIST_PUSH(p, tmp, n, cap, parse_expr_(p));
                p->nl_free = nl;
                expect(p, TC_TOK_RPAREN, "expected ')' to close tuple");
                tc_expr *e = new_expr(p, TC_E_TUPLE);
                e->line = lpline; e->col = lpcol;
                e->list = tmp; e->nlist = n;
                return e;
            }
            p->nl_free = nl;
            expect(p, TC_TOK_RPAREN, "expected ')'");
            if (first) first->paren = 1;
            return first;
        }

        case TC_TOK_LBRACKET: {                        /* array construction */
            uint32_t lbline = cur(p)->line; uint32_t lbcol = cur(p)->col;   /* the `[` position, not the post-`]` token */
            advance(p);
            int nl = nl_set(p, 1);
            tc_expr **tmp = NULL; int n = 0, cap = 0;
            if (!at(p, TC_TOK_RBRACKET)) {
                do {
                    int spread = match(p, TC_TOK_ELLIPSIS);
                    tc_expr *el = parse_expr_(p);
                    if (spread) {                       /* wrap `...e` so the checker flattens it */
                        tc_expr *s = new_expr(p, TC_E_UNARY); s->op = TC_TOK_ELLIPSIS; s->a = el; el = s;
                    }
                    LIST_PUSH(p, tmp, n, cap, el);
                } while (match(p, TC_TOK_COMMA) && !at(p, TC_TOK_RBRACKET));
            }
            p->nl_free = nl;
            expect(p, TC_TOK_RBRACKET, "expected ']' to close array");
            tc_expr *e = new_expr(p, TC_E_ARRAY);
            e->line = lbline; e->col = lbcol;          /* anchor at the `[`, so @Type/diagnostics point at the literal */
            e->list = tmp; e->nlist = n;
            return e;
        }

        case TC_TOK_LBRACE: {                           /* struct construction */
            advance(p);
            tc_expr *e = new_expr(p, TC_E_STRUCT);
            int nl = nl_set(p, 1);
            tc_expr **tmp = NULL; const char **fn = NULL; int *fl = NULL; signed char *fs = NULL;
            int n = 0, cap = 0, fncap = 0, flcap = 0, fscap = 0;
            int any_named = 0, any_spread = 0;
            if (!at(p, TC_TOK_RBRACE)) {
                do {
                    LIST_ROOM(p, fn, n, fncap); LIST_ROOM(p, fl, n, flcap); LIST_ROOM(p, fs, n, fscap);
                    fn[n] = NULL; fl[n] = 0; fs[n] = 0;
                    if (at(p, TC_TOK_ELLIPSIS)) {                       /* spread `...expr` (source kept bare) */
                        advance(p);
                        fs[n] = 1; any_spread = 1;
                        any_named = 1;                                  /* a `{…}` with a spread is a struct */
                    } else if (at(p, TC_TOK_IDENT) && nxt(p)->kind == TC_TOK_COLON) {
                        fn[n] = cur(p)->start; fl[n] = (int)cur(p)->len; advance(p); advance(p);
                        any_named = 1;
                    } else if (at(p, TC_TOK_IDENT) && (nxt(p)->kind == TC_TOK_COMMA || nxt(p)->kind == TC_TOK_RBRACE)) {
                        fn[n] = cur(p)->start; fl[n] = (int)cur(p)->len;   /* bare name `x`: `x: x` */
                        any_named = 1;
                    }
                    LIST_PUSH(p, tmp, n, cap, parse_expr_(p));
                } while (match(p, TC_TOK_COMMA) && !at(p, TC_TOK_RBRACE));
            }
            p->nl_free = nl;
            expect(p, TC_TOK_RBRACE, "expected '}' to close struct");
            e->list = tmp; e->nlist = n;
            if (any_named) { e->fnames = fn; e->fnamelens = fl; }
            /* Recorded only when a `...` was written: consumers read a NULL fname as
             * "spread source", so telling it from a positional element needs this. */
            if (any_spread) e->fspread = fs;
            return e;
        }

        case TC_KW_NEW: {
            tc_expr *e = new_expr(p, TC_E_NEW);
            advance(p);
            if (!at(p, TC_TOK_LPAREN)) e->type = parse_type(p);   /* optional instance type */
            expect(p, TC_TOK_LPAREN, "expected '(' after new");
            tc_expr **tmp = NULL; int n = 0, cap = 0;
            int nl = nl_set(p, 1);
            if (!at(p, TC_TOK_RPAREN)) { do LIST_PUSH(p, tmp, n, cap, parse_expr_(p)); while (match(p, TC_TOK_COMMA)); }
            p->nl_free = nl;
            expect(p, TC_TOK_RPAREN, "expected ')' to close new(...)");
            e->list = tmp; e->nlist = n;
            return e;
        }
        case TC_KW_FN: case TC_KW_CFN: {
            tc_expr *e = new_expr(p, TC_E_LAMBDA);
            e->is_cfn = at(p, TC_KW_CFN); advance(p);
            parse_params(p, &e->params, &e->nparams, &e->rest_done);
            if (match(p, TC_TOK_ARROW)) { e->type = parse_rettype(p); e->ret_const = take_bare_const(p); }
            if (match(p, TC_TOK_ASSIGN)) e->a = parse_expr_(p);
            else if (at(p, TC_TOK_LBRACE)) e->block = parse_block(p);
            else perror_at(p, "expected '=' or '{' for lambda body");
            return e;
        }
        case TC_KW_CHANNEL: {
            tc_expr *e = new_expr(p, TC_E_CHANNEL);
            advance(p);
            if (!match_lt_or_gen(p)) perror_at(p, "expected '<' in channel construction");
            e->type = parse_type(p);
            expect(p, TC_TOK_GT, "expected '>' in channel construction");
            expect(p, TC_TOK_LPAREN, "expected '(' in channel construction");
            int nl = nl_set(p, 1);
            if (!at(p, TC_TOK_RPAREN)) e->a = parse_expr_(p);
            p->nl_free = nl;
            expect(p, TC_TOK_RPAREN, "expected ')' in channel construction");
            return e;
        }
        case TC_KW_DO: {
            tc_expr *e = new_expr(p, TC_E_DO);
            advance(p);
            e->block = parse_block(p);
            return e;
        }
        case TC_KW_SELECT: return parse_select_expr(p);
        case TC_KW_PROCESS: case TC_KW_STRING: case TC_KW_INBOX: {
            /* `process.pid()` / `string(x)` / `inbox<T>(n)`: emit an ident, postfix handles `.m()`/`(…)` */
            if (t->kind == TC_KW_STRING && nxt(p)->kind != TC_TOK_LPAREN && nxt(p)->kind != TC_TOK_DOT) {
                perror_at(p, "expected an expression");
                tc_expr *e = new_expr(p, TC_E_ERROR); advance(p); return e;
            }
            tc_expr *e = new_expr(p, TC_E_IDENT);
            e->name = t->start; e->namelen = (int)t->len;
            advance(p);
            return e;
        }

        default:
            perror_at(p, "expected an expression");
            {
                tc_expr *e = new_expr(p, TC_E_ERROR);
                if (t->kind != TC_KW_LET && t->kind != TC_KW_RETURN && t->kind != TC_KW_WHILE && t->kind != TC_KW_FOR &&
                    t->kind != TC_KW_FOREACH && t->kind != TC_KW_BREAK && t->kind != TC_KW_CONTINUE && t->kind != TC_KW_FN &&
                    t->kind != TC_KW_TYPE && t->kind != TC_TOK_RBRACE && t->kind != TC_TOK_EOF)
                    advance(p);
                return e;
            }
    }
}

static int at_shr(tc_parser *p);
static int is_prefix_op(tc_token_kind k);
/* A token that begins an operand: after `a < b >`, it makes the `>` a comparison. */
static int starts_operand(tc_token_kind k) {
    if (k == TC_KW_AS || k == TC_KW_IS || k == TC_KW_IN || k == TC_KW_ELSE) return 0;
    return TC_TOK_IS_WORD(k) || k == TC_TOK_INT || k == TC_TOK_FLOAT || k == TC_TOK_DOUBLE || k == TC_TOK_STR ||
           k == TC_TOK_BINSTR || k == TC_TOK_LBRACKET || k == TC_TOK_LBRACE || is_prefix_op(k);
}

/* A call argument; `...expr` is read as a spread, which the checker refuses in a call. */
static tc_expr *parse_call_arg(tc_parser *p) {
    if (at(p, TC_TOK_ELLIPSIS)) {
        tc_expr *s = new_expr(p, TC_E_UNARY); s->op = TC_TOK_ELLIPSIS; advance(p);
        s->a = parse_expr_(p);
        return s;
    }
    return parse_expr_(p);
}

static tc_expr *parse_postfix(tc_parser *p) {
    tc_expr *e = parse_atom(p);
    int d0 = p->depth;
    for (;;) {
        deeper(p);
        if (at(p, TC_TOK_DOT) || at(p, TC_TOK_QDOT)) {
            int nullable = at(p, TC_TOK_QDOT);
            uint32_t opl = cur(p)->line, opc = cur(p)->col;   /* anchor diagnostics at the `.`/`?.` itself,
                                                              * not at the member name after it */
            advance(p);
            if (at(p, TC_TOK_LBRACE)) {
                perror_at(p, "'a.{...}' is not valid syntax; write a struct literal with a spread: '{ ...a, x: 5 }'");
                p->depth = d0;
                return e;
            } else {
                tc_expr *m = new_expr(p, TC_E_MEMBER);
                m->line = opl; m->col = opc;
                m->a = e; m->op = nullable ? TC_TOK_QDOT : TC_TOK_DOT;
                e->member_base = 1;
                tc_token *mt = cur(p);                       /* a member name may be any word (incl. keywords: `.yield`) */
                char c0 = mt->len > 0 ? mt->start[0] : 0;
                if (mt->kind == TC_TOK_IDENT || (c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_') {
                    m->name = mt->start; m->namelen = (int)mt->len; advance(p);
                } else perror_at(p, "expected member name after '.'");
                e = m;
            }
        } else if ((at(p, TC_TOK_LPAREN) || (at(p, TC_TOK_QUESTION) && nxt(p)->kind == TC_TOK_LPAREN && adjacent(cur(p), nxt(p)))) &&
                   !at_line_start(p)) {   /* call; `f?(args)` calls f when it is not null */
            int optional = match(p, TC_TOK_QUESTION);
            advance(p);
            int nl = nl_set(p, 1);
            tc_expr **tmp = NULL; int n = 0, cap = 0;
            if (!at(p, TC_TOK_RPAREN)) {
                do LIST_PUSH(p, tmp, n, cap, parse_call_arg(p)); while (match(p, TC_TOK_COMMA));
            }
            p->nl_free = nl;
            expect(p, TC_TOK_RPAREN, "expected ')' to close call");
            tc_expr *c = new_expr(p, TC_E_CALL);
            c->a = e; c->line = e->line; c->col = e->col;   /* point at the call's start, not the token after ')' */
            c->list = tmp; c->nlist = n;
            if (optional) c->op = TC_TOK_QUESTION;
            e = c;
        } else if (at(p, TC_TOK_LBRACKET) && !at_line_start(p)) {   /* index */
            advance(p);
            int nl = nl_set(p, 1);
            tc_expr **tmp = NULL; int n = 0, cap = 0;
            if (!at(p, TC_TOK_RBRACKET)) {
                do LIST_PUSH(p, tmp, n, cap, parse_expr_(p)); while (match(p, TC_TOK_COMMA));
            }
            p->nl_free = nl;
            expect(p, TC_TOK_RBRACKET, "expected ']' to close index");
            tc_expr *ix = new_expr(p, TC_E_INDEX);
            ix->a = e; ix->line = e->line; ix->col = e->col;
            ix->list = tmp; ix->nlist = n;
            e = ix;
        } else if ((at(p, TC_TOK_GENOPEN) || at(p, TC_TOK_LT)) &&   /* f<T>(…) call, or name<T> generic ref */
                   (e->kind == TC_E_IDENT || e->kind == TC_E_MEMBER)) {
            /* spec B.3: `f< int >(x)` and `f<(fn() -> int)?>` too, unless an operand follows the `>` */
            int spaced = at(p, TC_TOK_LT);
            int sp = p->pos, se = p->errors, sd = p->ndiags, su = p->uses_shared, so = p->nopaques;
            advance(p);
            tc_type **tt = NULL; int tn = 0, tcap = 0;
            do LIST_PUSH(p, tt, tn, tcap, parse_type(p)); while (match(p, TC_TOK_COMMA));
            int closed = p->errors == se && at(p, TC_TOK_GT) && !at_shr(p);
            if (closed && spaced && nxt(p)->kind != TC_TOK_LPAREN && nxt(p)->line == cur(p)->line && starts_operand(nxt(p)->kind))
                closed = 0;
            if (closed) {
                advance(p);                              /* close '>' */
                if (at(p, TC_TOK_LPAREN)) {
                    advance(p);
                    int nl = nl_set(p, 1);
                    tc_expr **atmp = NULL; int an = 0, acap = 0;
                    if (!at(p, TC_TOK_RPAREN)) { do LIST_PUSH(p, atmp, an, acap, parse_call_arg(p)); while (match(p, TC_TOK_COMMA)); }
                    p->nl_free = nl;
                    expect(p, TC_TOK_RPAREN, "expected ')' to close call");
                    tc_expr *c = new_expr(p, TC_E_CALL);
                    c->a = e; c->line = e->line; c->col = e->col;   /* at the call's start, as a call without type arguments */
                    c->list = atmp; c->nlist = an;
                    c->tlist = tt; c->ntlist = tn;
                    e = c;
                } else {
                    e->tlist = tt; e->ntlist = tn;  /* generic reference */
                }
            } else if (!p->too_deep) {
                p->pos = sp; p->errors = se; p->ndiags = sd; /* not generics → leave for the binary level */
                p->uses_shared = su; p->nopaques = so;
                break;
            } else break;
        } else if ((at(p, TC_TOK_INC) || at(p, TC_TOK_DEC)) && !at_line_start(p)) {
            tc_expr *po = new_expr(p, TC_E_POSTOP);
            po->a = e; po->op = advance(p).kind;
            e = po;
        } else if (at(p, TC_TOK_BANG) && !at_line_start(p)) {   /* denull */
            uint32_t bl = cur(p)->line, bc = cur(p)->col;   /* anchor at the `!`; new_expr would take the
                                                            * NEXT token, which at end-of-line is the next
                                                            * line entirely */
            advance(p);
            tc_expr *d = new_expr(p, TC_E_DENULL); d->line = bl; d->col = bc; d->a = e; e = d;
        } else break;
    }
    p->depth = d0;
    return e;
}

static tc_expr *parse_unary(tc_parser *p);

/* level 4: `is` / `as` / `as?` over a unary operand — `-n as uint` is `(-n) as uint`, `!s is C` is `(!s) is C` */
static tc_expr *parse_cast(tc_parser *p) {
    tc_expr *e = parse_unary(p);
    int d0 = p->depth;
    for (;;) {
        deeper(p);
        if (at(p, TC_KW_IS)) {
            advance(p);
            tc_expr *is = new_expr(p, TC_E_IS); is->a = e; is->type = parse_type(p);
            e = is;
        } else if (at(p, TC_KW_AS)) {
            tc_token as_tok = advance(p);
            tc_cast_op cop = TC_CAST_AS;
            if (at(p, TC_TOK_BANG) && adjacent(&as_tok, cur(p))) {
                perror_at(p, "'as!' is not valid syntax; write '(x as? T)!'");
                advance(p);
            } else if (at(p, TC_TOK_QUESTION) && adjacent(&as_tok, cur(p))) { advance(p); cop = TC_CAST_AS_QUESTION; }
            tc_expr *c = new_expr(p, TC_E_CAST); c->a = e; c->cast_op = cop; c->type = parse_type(p);
            e = c;
        } else break;
    }
    p->depth = d0;
    return e;
}

static int is_prefix_op(tc_token_kind k) {
    return k == TC_TOK_BANG || k == TC_TOK_TILDE || k == TC_TOK_MINUS ||
           k == TC_TOK_PLUS || k == TC_TOK_INC || k == TC_TOK_DEC || k == TC_TOK_HASH;
}
static int can_start_expr(tc_token_kind k) {
    switch (k) {
        case TC_TOK_RBRACE: case TC_TOK_RPAREN: case TC_TOK_RBRACKET:
        case TC_TOK_COMMA: case TC_TOK_SEMICOLON: case TC_TOK_EOF:
            return 0;
        default: return 1;
    }
}
/* `when h as x { … }` (statement form) / `when h as x => expr` (expression form): the body
 * runs in h's owner process. It is parsed into a lambda `fn(mut x) …` so the binder and
 * codegen see an ordinary closure; the checker types it against the handle's element type
 * (tc_chk_expr.c, type_of_when). The handle is a postfix expression, so the `as` is ours,
 * not a cast. */
static tc_expr *parse_branch_value(tc_parser *p);

static tc_expr *parse_with(tc_parser *p) {
    tc_expr *e = new_expr(p, TC_E_WITH); advance(p);
    e->a = parse_postfix(p);
    e->b = new_expr(p, TC_E_LAMBDA); e->b->mode = 9;
    if (match(p, TC_TOK_FATARROW)) {
        if (at(p, TC_TOK_LBRACE))
            perror_rule(p, TC_RULE_EXPR_BRACE_AFTER_ARROW, "a value after '=>' cannot start with '{': a struct literal is written in parentheses");
        e->b->a = parse_expr_(p);
    } else e->b->block = parse_block(p);
    return e;
}

static tc_expr *parse_when(tc_parser *p) {
    tc_expr *e = new_expr(p, TC_E_WHEN); advance(p);
    e->a = parse_postfix(p);
    expect(p, TC_KW_AS, "expected 'as' after the handle in 'when'");
    tc_expr *body = new_expr(p, TC_E_LAMBDA);
    tc_param *prm = tc_arena_alloc(p->arena, sizeof(tc_param)); memset(prm, 0, sizeof(*prm));
    prm->is_mut = 1;
    if (at(p, TC_TOK_IDENT)) { prm->name = cur(p)->start; prm->namelen = (int)cur(p)->len; advance(p); }
    else perror_at(p, "expected a name after 'as' in 'when'");
    body->params = prm; body->nparams = 1;
    if (match(p, TC_TOK_FATARROW)) { e->mode = 1; body->a = parse_branch_value(p); }
    else if (at(p, TC_TOK_LBRACE)) body->block = parse_block(p);
    else perror_at(p, "expected '=>' or '{' after 'when … as name'");
    e->b = body;
    p->uses_shared = 1;
    return e;
}

static tc_expr *parse_unary_level(tc_parser *p) {
    switch (cur(p)->kind) {
        case TC_KW_THROW: {
            /* `'throw' Expr` (spec §grammar), NOT `throw Unary`: with a unary operand
             * `throw "worker " + id + " failed"` parsed as `(throw "worker ") + id + …`.
             * The message silently became just the first literal — and nothing complained,
             * because `throw` types as `never` and `never + T` is `never` (bottom absorbs),
             * so the whole malformed expression still type-checked. */
            tc_expr *e = new_expr(p, TC_E_THROW); advance(p); e->a = parse_expr_(p); return e;
        }
        case TC_KW_CORO: {
            tc_expr *e = new_expr(p, TC_E_COROUTINE); advance(p); e->a = parse_unary(p); return e;
        }
        case TC_KW_SPAWN: {
            tc_expr *e = new_expr(p, TC_E_SPAWN); advance(p);
            e->a = parse_unary(p);
            return e;
        }
        case TC_KW_SHARED: {
            /* `shared spawn f(args)` → `__sharedSpawn(fn() = f(args))`: the call runs in the new
             * process, which keeps the result as the owner (std.concurrent.shared). */
            tc_expr *e = new_expr(p, TC_E_CALL); advance(p);
            if (!match(p, TC_KW_SPAWN)) { perror_at(p, "expected 'spawn' after 'shared'"); return e; }
            tc_expr *call = parse_unary(p);
            if (call && call->kind != TC_E_CALL) perror_at(p, "'shared spawn' requires a function call");
            tc_expr *th = new_expr(p, TC_E_LAMBDA); th->line = e->line; th->col = e->col; th->a = call; th->shared_init = 1;
            tc_expr *callee = new_expr(p, TC_E_IDENT); callee->line = e->line; callee->col = e->col;
            callee->name = tc_kw_shared_spawn; callee->namelen = 13;
            e->a = callee;
            tc_expr *tmp[1] = { th }; e->list = copy_exprs(p, tmp, 1); e->nlist = 1;
            p->uses_shared = 1;
            return e;
        }
        case TC_KW_WITH: return parse_with(p);
        case TC_KW_WHEN: return parse_when(p);
        case TC_KW_YIELD: {
            tc_expr *e = new_expr(p, TC_E_YIELD);
            tc_token y = advance(p);
            if (at(p, TC_TOK_BANG) && adjacent(&y, cur(p))) perror_at(p, "'yield!' is not valid syntax: a coroutine ends with 'return'");
            if (can_start_expr(cur(p)->kind) && cur(p)->line == y.line) e->a = parse_expr_(p);
            return e;
        }
        default: break;
    }
    if (is_prefix_op(cur(p)->kind)) {
        tc_expr *u = new_expr(p, TC_E_UNARY);
        u->op = advance(p).kind;
        u->a = parse_unary(p);
        return u;
    }
    return parse_postfix(p);
}

static tc_expr *parse_unary(tc_parser *p) {
    int d0 = p->depth;
    deeper(p);
    tc_expr *e = parse_unary_level(p);
    p->depth = d0;
    return e;
}

static tc_expr *binary(tc_parser *p, tc_expr *l, tc_token_kind op, tc_expr *r) {
    tc_expr *e = tc_arena_alloc(p->arena, sizeof(tc_expr));
    memset(e, 0, sizeof(*e));
    e->kind = TC_E_BINARY; e->op = op; e->a = l; e->b = r;
    e->line = l->line; e->col = l->col;
    return e;
}

/* NB: capture the operator token in a local BEFORE parsing the RHS — C does not
 * specify argument evaluation order, so `binary(.., advance().kind, parse())`
 * could parse the RHS first and swallow the operator. */
/* The binary ladder follows the spec's table (2.9.1), every level left-associative, tightest first:
 * 5 `* / %` · 6 `+ -` · 7 `<< >>` · 8 `&` · 9 `^` · 10 `|` · 11 `< <= > >=` · 12 `== !=` · 13 `&&` · 14 `|| ??` */
static tc_expr *parse_mul(tc_parser *p) {
    tc_expr *e = parse_cast(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_STAR) || at(p, TC_TOK_SLASH) || at(p, TC_TOK_PERCENT)) {
        deeper(p);
        tc_token_kind op = advance(p).kind;
        e = binary(p, e, op, parse_cast(p));
    }
    p->depth = d0;
    return e;
}
static tc_expr *parse_add(tc_parser *p) {
    tc_expr *e = parse_mul(p);
    int d0 = p->depth;
    while ((at(p, TC_TOK_PLUS) || at(p, TC_TOK_MINUS)) && !at_line_start(p)) {
        deeper(p);
        tc_token_kind op = advance(p).kind;
        e = binary(p, e, op, parse_mul(p));
    }
    p->depth = d0;
    return e;
}
/* `>>` is two adjacent `>` tokens (the lexer keeps them apart for generic closes) */
static int at_shr(tc_parser *p) { return at(p, TC_TOK_GT) && nxt(p)->kind == TC_TOK_GT && adjacent(cur(p), nxt(p)); }
static tc_expr *parse_shift(tc_parser *p) {
    tc_expr *e = parse_add(p);
    int d0 = p->depth;
    for (;;) {
        deeper(p);
        if (at(p, TC_TOK_SHL)) { advance(p); e = binary(p, e, TC_TOK_SHL, parse_add(p)); }
        else if (at_shr(p)) { advance(p); advance(p); e = binary(p, e, TC_OP_SHR, parse_add(p)); }
        else break;
    }
    p->depth = d0;
    return e;
}
static tc_expr *parse_band(tc_parser *p) {
    tc_expr *e = parse_shift(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_AMP)) { deeper(p); advance(p); e = binary(p, e, TC_TOK_AMP, parse_shift(p)); }
    p->depth = d0;
    return e;
}
static tc_expr *parse_bxor(tc_parser *p) {
    tc_expr *e = parse_band(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_CARET)) { deeper(p); advance(p); e = binary(p, e, TC_TOK_CARET, parse_band(p)); }
    p->depth = d0;
    return e;
}
static tc_expr *parse_bor(tc_parser *p) {
    tc_expr *e = parse_bxor(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_PIPE)) { deeper(p); advance(p); e = binary(p, e, TC_TOK_PIPE, parse_bxor(p)); }
    p->depth = d0;
    return e;
}
static tc_expr *parse_relational(tc_parser *p) {
    tc_expr *e = parse_bor(p);
    int d0 = p->depth;
    for (;;) {
        deeper(p);
        if (at(p, TC_TOK_LT) || at(p, TC_TOK_GENOPEN)) {        /* GENOPEN: leftover after a failed generic-args probe */
            advance(p); e = binary(p, e, TC_TOK_LT, parse_bor(p));
        } else if (at(p, TC_TOK_GT) && !at_shr(p)) {
            advance(p); e = binary(p, e, TC_TOK_GT, parse_bor(p));
        } else if (at(p, TC_TOK_LE) || at(p, TC_TOK_GE)) {
            tc_token_kind op = advance(p).kind;
            e = binary(p, e, op, parse_bor(p));
        } else break;
    }
    p->depth = d0;
    return e;
}
static tc_expr *parse_equality(tc_parser *p) {
    tc_expr *e = parse_relational(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_EQ) || at(p, TC_TOK_NE)) {
        deeper(p);
        tc_token_kind op = advance(p).kind;
        e = binary(p, e, op, parse_relational(p));
    }
    p->depth = d0;
    return e;
}
static tc_expr *parse_and(tc_parser *p) {
    tc_expr *e = parse_equality(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_ANDAND)) { deeper(p); advance(p); e = binary(p, e, TC_TOK_ANDAND, parse_equality(p)); }
    p->depth = d0;
    return e;
}
static tc_expr *parse_or(tc_parser *p) {
    tc_expr *e = parse_and(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_OROR) || at(p, TC_TOK_COALESCE)) {
        deeper(p);
        tc_token_kind op = advance(p).kind;
        e = binary(p, e, op, parse_and(p));
    }
    p->depth = d0;
    return e;
}

/* ---- conditional expression forms (if / match) ------------------------ */

/* A value after `=>`, or after the `else` of an `if` expression: the checker reports one that starts with `{`. */
static tc_expr *parse_branch_value(tc_parser *p) {
    int brace = at(p, TC_TOK_LBRACE);
    tc_expr *v = parse_expr_(p);
    if (v) v->brace_start = brace;
    return v;
}

static tc_expr *parse_if_expr(tc_parser *p) {
    int d0 = p->depth;
    deeper(p);
    tc_expr *e = new_expr(p, TC_E_IF);
    advance(p);                                   /* if */
    e->a = parse_or(p);                           /* condition */
    expect(p, TC_TOK_FATARROW, "expected '=>' in if-expression");
    e->b = parse_branch_value(p);                  /* then */
    if (match(p, TC_KW_ELSE))
        e->c = at(p, TC_KW_IF) ? parse_if_expr(p) : parse_branch_value(p);
    p->depth = d0;
    return e;
}

static tc_expr *parse_match_expr(tc_parser *p) {
    tc_expr *e = new_expr(p, TC_E_MATCH);
    advance(p);                                   /* match */
    e->a = parse_or(p);                           /* target */
    expect(p, TC_TOK_LBRACE, "expected '{' to open match");
    tc_case *tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        tc_case c; memset(&c, 0, sizeof(c));
        c.pat = parse_or(p);                      /* pattern parsed as an expression */
        tc_expr **alts = NULL; int nalts = 0, altcap = 0;
        while (match(p, TC_TOK_COMMA)) LIST_PUSH(p, alts, nalts, altcap, parse_or(p));
        if (nalts > 0) { c.alts = alts; c.nalts = nalts; }
        if (match(p, TC_KW_IF)) c.guard = parse_or(p);
        expect(p, TC_TOK_FATARROW, "expected '=>' in match arm");
        c.body = parse_branch_value(p);
        LIST_PUSH(p, tmp, n, cap, c);
        if (!match(p, TC_TOK_COMMA)) break;
        if (p->pos == before) advance(p);          /* progress guard */
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close match");
    e->cases = tmp; e->ncases = n;
    return e;
}

/* select arm pattern: `v << endpoint`, `endpoint >> message`, or `_`. The message is a whole
 * expression, so `ch >> a & 3` sends `a & 3`; the ladder would take `(ch >> a) & 3`. */
static tc_expr *parse_select_pat(tc_parser *p) {
    tc_expr *lhs = parse_add(p);
    if (at(p, TC_TOK_SHL)) {
        if (lhs->kind != TC_E_IDENT && lhs->kind != TC_E_WILDCARD) perror_at(p, "a select receive arm binds a name or '_'");
        advance(p); return binary(p, lhs, TC_TOK_SHL, parse_or(p));
    }
    if (at_shr(p)) { advance(p); advance(p); return binary(p, lhs, TC_OP_SHR, parse_or(p)); }
    if (lhs->kind != TC_E_WILDCARD) perror_at(p, "expected '<<' or '>>' in select arm");
    return lhs;
}

/* `select { v << ch => value, ch >> x => value, _ => value }` as an expression:
 * arms yield values, the select's type is their LUB. pat = SHL/SHR binop or `_`. */
static tc_expr *parse_select_expr(tc_parser *p) {
    tc_expr *e = new_expr(p, TC_E_SELECT);
    advance(p);                                   /* select */
    expect(p, TC_TOK_LBRACE, "expected '{' to open select");
    tc_case *tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        tc_case c; memset(&c, 0, sizeof(c));
        c.pat = parse_select_pat(p);
        expect(p, TC_TOK_FATARROW, "expected '=>' in select arm");
        c.body = parse_branch_value(p);
        LIST_PUSH(p, tmp, n, cap, c);
        if (!match(p, TC_TOK_COMMA)) break;
        if (p->pos == before) advance(p);
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close select");
    e->cases = tmp; e->ncases = n;
    return e;
}

static tc_expr *parse_conditional(tc_parser *p) {
    switch (cur(p)->kind) {
        case TC_KW_IF:    return parse_if_expr(p);
        case TC_KW_MATCH: return parse_match_expr(p);
        case TC_KW_LET: {                            /* `let x = … (, …)* in body` */
            tc_expr *e = new_expr(p, TC_E_LETIN);
            advance(p);
            tc_stmt *ls = new_stmt(p, TC_S_LET);
            parse_vardecls(p, &ls->vars, &ls->nvars);
            e->block = ls;
            expect(p, TC_KW_IN, "expected 'in' in let-in expression");
            e->a = parse_expr_(p);
            return e;
        }
        default:          return parse_or(p);
    }
}

static int is_assign_op(tc_token_kind k) {
    switch (k) {
        case TC_TOK_ASSIGN:
        case TC_TOK_PLUS_ASSIGN: case TC_TOK_MINUS_ASSIGN: case TC_TOK_STAR_ASSIGN:
        case TC_TOK_SLASH_ASSIGN: case TC_TOK_PERCENT_ASSIGN: case TC_TOK_AMP_ASSIGN:
        case TC_TOK_PIPE_ASSIGN: case TC_TOK_CARET_ASSIGN: case TC_TOK_SHL_ASSIGN:
        case TC_TOK_SHR_ASSIGN:
            return 1;
        default: return 0;
    }
}
/* level 16: assignment is right-associative — `a = b = c` is `a = (b = c)` */
static tc_expr *parse_assign(tc_parser *p) {
    tc_expr *e = parse_conditional(p);
    if (at(p, TC_TOK_REBIND)) {
        tc_expr *error = new_expr(p, TC_E_ERROR);
        perror_at(p, "':=' is not valid syntax; use '=' with an assignable binding");
        advance(p);
        (void)parse_expr_(p);                     /* consume the RHS without retaining a rebinding AST */
        return error;
    }
    if (is_assign_op(cur(p)->kind)) {
        tc_token_kind op = advance(p).kind;
        tc_expr *r = parse_expr_(p);
        tc_expr *a = new_expr(p, TC_E_ASSIGN);
        a->op = op; a->a = e; a->b = r; a->line = e->line; a->col = e->col;
        e = a;
    }
    return e;
}

static tc_expr *parse_expr_(tc_parser *p) {
    int d0 = p->depth;
    deeper(p);
    tc_expr *e = parse_assign(p);
    p->depth = d0;
    return e;
}

tc_expr *tc_parse_expr(tc_parser *p) {
    tc_expr *e = parse_expr_(p);
    if (!at(p, TC_TOK_EOF)) perror_at(p, "unexpected trailing tokens after expression");
    free(p->opaques); p->opaques = NULL; p->nopaques = p->opaques_cap = 0;
    parse_print(p);
    return e;
}
tc_type *tc_parse_type_toplevel(tc_parser *p) {
    tc_type *t = parse_type(p);
    if (!at(p, TC_TOK_EOF)) perror_at(p, "unexpected trailing tokens after type");
    free(p->opaques); p->opaques = NULL; p->nopaques = p->opaques_cap = 0;
    parse_print(p);
    return t;
}

/* ---- generics, params, var decls -------------------------------------- */

/* An operator-constraint expression (`-T`, `(A > B)`, `(T + int)`): its atoms may be
 * generic params OR concrete type names, so it can't reuse the value-expression parser.
 * Type keywords are captured as ident leaves (resolved against the bindings at use). */
static tc_expr *parse_opcon_expr(tc_parser *p);
static tc_expr *parse_opcon_atom(tc_parser *p);
static tc_expr *parse_opcon_atom_level(tc_parser *p) {
    if (at(p, TC_TOK_MINUS) || at(p, TC_TOK_PLUS) || at(p, TC_TOK_BANG) || at(p, TC_TOK_TILDE) || at(p, TC_TOK_HASH) ||
        at(p, TC_TOK_INC) || at(p, TC_TOK_DEC)) {
        tc_expr *e = new_expr(p, TC_E_UNARY); e->op = advance(p).kind; e->a = parse_opcon_atom(p); return e;
    }
    if (at(p, TC_TOK_LPAREN)) {
        advance(p); tc_expr *e = parse_opcon_expr(p); expect(p, TC_TOK_RPAREN, "expected ')'"); return e;
    }
    tc_expr *e = new_expr(p, TC_E_IDENT);          /* IDENT or type keyword → ident leaf */
    e->name = cur(p)->start; e->namelen = (int)cur(p)->len; advance(p);
    return e;
}
static tc_expr *parse_opcon_atom(tc_parser *p) {
    int d0 = p->depth;
    deeper(p);
    tc_expr *e = parse_opcon_atom_level(p);
    p->depth = d0;
    return e;
}
static tc_expr *parse_opcon_expr(tc_parser *p) {
    tc_expr *e = parse_opcon_atom(p);
    int d0 = p->depth;
    while (at(p, TC_TOK_PLUS) || at(p, TC_TOK_MINUS) || at(p, TC_TOK_STAR) || at(p, TC_TOK_SLASH) ||
           at(p, TC_TOK_PERCENT) || at(p, TC_TOK_LT) || at(p, TC_TOK_GT) || at(p, TC_TOK_LE) ||
           at(p, TC_TOK_GE) || at(p, TC_TOK_EQ) || at(p, TC_TOK_NE) || at(p, TC_TOK_ANDAND) ||
           at(p, TC_TOK_OROR) || at(p, TC_TOK_AMP) || at(p, TC_TOK_PIPE) || at(p, TC_TOK_CARET) ||
           at(p, TC_TOK_SHL)) {
        deeper(p);
        if (at(p, TC_TOK_GT) && nxt(p)->kind == TC_TOK_GT && adjacent(cur(p), nxt(p))) {   /* `>>` is two GT tokens — the
                                                                                        * same TC_OP_SHR the body's `x >> y` gets */
            advance(p); advance(p); e = binary(p, e, TC_OP_SHR, parse_opcon_atom(p)); continue;
        }
        tc_token_kind op = advance(p).kind;
        e = binary(p, e, op, parse_opcon_atom(p));
    }
    p->depth = d0;
    return e;
}

static void parse_generics(tc_parser *p, tc_generic **out, int *nout) {
    *out = NULL; *nout = 0;
    p->gen_opcons = NULL; p->gen_nopcons = 0;
    if (!at_lt_or_gen(p)) return;
    advance(p);
    tc_generic *tmp = NULL; int n = 0, cap = 0;
    if (at(p, TC_TOK_IDENT)) {
        do {
            if (!at(p, TC_TOK_IDENT)) break;
            tc_generic g; memset(&g, 0, sizeof g);
            g.name = cur(p)->start; g.namelen = (int)cur(p)->len; advance(p);
            if (match(p, TC_TOK_COLON)) g.constraint = parse_type(p);
            LIST_PUSH(p, tmp, n, cap, g);
        } while (match(p, TC_TOK_COMMA));
    }
    p->gen_opcons = NULL; p->gen_nopcons = 0;
    if (match(p, TC_TOK_OROR)) {
        /* operator constraints, e.g. `R || (A > B) -> R`, `R || -T -> R` (comma-separated):
         * each is `<expr> -> <result-param>`; the result param's type is `typeof(expr)`. */
        tc_opcon *octmp = NULL; int on = 0, ocap = 0;
        do {
            tc_opcon oc; memset(&oc, 0, sizeof(oc));
            oc.expr = parse_opcon_expr(p);                 /* the operator expression (stops at `->`) */
            if (match(p, TC_TOK_ARROW)) {
                /* a bare param name (`… -> R`) drives inference; a primitive name (`… -> bool`)
                 * types the operator in the body and is checked at the call; any other type is consumed */
                int prim = at(p, TC_KW_INT) || at(p, TC_KW_UINT) || at(p, TC_KW_BYTE) || at(p, TC_KW_BOOL) ||
                           at(p, TC_KW_STRING) || at(p, TC_KW_F32) || at(p, TC_KW_F64);
                if ((at(p, TC_TOK_IDENT) || prim) && (nxt(p)->kind == TC_TOK_COMMA || nxt(p)->kind == TC_TOK_GT || nxt(p)->kind == TC_TOK_GENOPEN)) {
                    oc.result = cur(p)->start; oc.resultlen = (int)cur(p)->len; advance(p);
                } else {
                    parse_type(p);
                }
            }
            LIST_PUSH(p, octmp, on, ocap, oc);
        } while (match(p, TC_TOK_COMMA) && !at(p, TC_TOK_GT) && !at(p, TC_TOK_GENOPEN) && !at(p, TC_TOK_EOF));
        if (on) { p->gen_opcons = octmp; p->gen_nopcons = on; }
    }
    expect(p, TC_TOK_GT, "expected '>' to close generic parameters");
    if (n) { *out = tmp; *nout = n; }
}

/* One parameter declaration: `[mut] name: type [= default]`, `name` alone (inferred) or a bare type. */
static void parse_param_one(tc_parser *p, tc_param *pr) {
    memset(pr, 0, sizeof(*pr));
    pr->is_mut = match(p, TC_KW_MUT);
    pr->flows = match(p, TC_TOK_STAR);
    tc_token_kind next = after_param_name(p);
    if ((at(p, TC_TOK_IDENT) || cur(p)->kind > TC_KW__FIRST) && next == TC_TOK_COLON) {
        reserved_as_name(p, "a reserved word cannot name a parameter");
        take_param_name(p, pr);
        advance(p);
        pr->type = parse_type(p);
    } else if (at(p, TC_TOK_IDENT) &&
               (next == TC_TOK_COMMA || next == TC_TOK_RPAREN || next == TC_TOK_ASSIGN)) {
        take_param_name(p, pr);
    } else {
        pr->type = parse_type(p);                                    /* unnamed param: just a type */
    }
    if (match(p, TC_TOK_ASSIGN)) pr->def = parse_expr_(p);
}

/* A parameter list; a `...( … )` group's components are parameters whose type is the component type's
 * array, marked `rest`. *rest_bad: 1 for an empty group, 2 for a second one. */
static void parse_params(tc_parser *p, tc_param **out, int *nout, int *rest_bad) {
    *out = NULL; *nout = 0; *rest_bad = 0;
    expect(p, TC_TOK_LPAREN, "expected '(' for parameter list");
    tc_param *tmp = NULL; int n = 0, cap = 0, groups = 0;
    if (!at(p, TC_TOK_RPAREN)) {
        do {
            if (at(p, TC_TOK_ELLIPSIS) && nxt(p)->kind == TC_TOK_LPAREN) {
                advance(p); advance(p);
                if (++groups > 1) *rest_bad = 2;
                if (at(p, TC_TOK_RPAREN)) *rest_bad = 1;
                else do {
                    tc_param pr; parse_param_one(p, &pr);
                    pr.rest = 1;
                    if (pr.type) { tc_type *a = new_type(p, TC_T_ARRAY); a->line = pr.type->line; a->col = pr.type->col; a->of = pr.type; pr.type = a; }
                    LIST_PUSH(p, tmp, n, cap, pr);
                } while (match(p, TC_TOK_COMMA));
                expect(p, TC_TOK_RPAREN, "expected ')' to close the rest group");
                continue;
            }
            tc_param pr; parse_param_one(p, &pr);
            LIST_PUSH(p, tmp, n, cap, pr);
        } while (match(p, TC_TOK_COMMA));
    }
    expect(p, TC_TOK_RPAREN, "expected ')' to close parameter list");
    if (n) { *out = tmp; *nout = n; }
}

static void parse_vardecls(tc_parser *p, tc_vardecl **out, int *nout) {
    tc_vardecl *tmp = NULL; int n = 0, cap = 0;
    do {
        tc_vardecl v; memset(&v, 0, sizeof(v));
        v.is_local = match(p, TC_KW_LOCAL);
        v.is_const = match(p, TC_KW_CONST);
        if (at(p, TC_TOK_LBRACKET) || at(p, TC_TOK_LBRACE) || at(p, TC_TOK_LPAREN)) {
            tc_token_kind open = cur(p)->kind;
            tc_token_kind close = open == TC_TOK_LBRACKET ? TC_TOK_RBRACKET
                                : open == TC_TOK_LBRACE   ? TC_TOK_RBRACE : TC_TOK_RPAREN;
            v.dkind = open == TC_TOK_LBRACKET ? '[' : open == TC_TOK_LBRACE ? '{' : '(';
            advance(p);
            const char **nm = NULL; int *ln = NULL; int dn = 0;      /* binding (target) names */
            const char **fnm = NULL; int *fln = NULL;                 /* source field names (renames) */
            signed char *nul = NULL; uint32_t *dll = NULL; int rest = -1;
            int nmcap = 0, lncap = 0, fnmcap = 0, flncap = 0, nulcap = 0, dllcap = 0;
            if (!at(p, close)) {
                do {
                    int is_rest = match(p, TC_TOK_ELLIPSIS) ? 1 : 0;   /* spread `...rest` */
                    if (rest >= 0) v.dbadspread = 1;
                    const char *field = NULL; int fieldlen = 0;
                    if (open == TC_TOK_LBRACE && at(p, TC_TOK_IDENT) && nxt(p)->kind == TC_TOK_COLON) {   /* `field:` rename */
                        field = cur(p)->start; fieldlen = (int)cur(p)->len; advance(p); advance(p);
                    }
                    if (at(p, TC_TOK_IDENT) || at(p, TC_TOK_WILDCARD)) {
                        LIST_ROOM(p, nm, dn, nmcap); LIST_ROOM(p, ln, dn, lncap); LIST_ROOM(p, fnm, dn, fnmcap);
                        LIST_ROOM(p, fln, dn, flncap); LIST_ROOM(p, nul, dn, nulcap); LIST_ROOM(p, dll, dn, dllcap);
                        nm[dn] = cur(p)->start; ln[dn] = (int)cur(p)->len; dll[dn] = cur(p)->line;
                        fnm[dn] = field ? field : cur(p)->start; fln[dn] = field ? fieldlen : (int)cur(p)->len;
                        nul[dn] = 0; if (is_rest) rest = dn; dn++;
                        advance(p);
                    }
                    if (match(p, TC_TOK_QUESTION) && dn > 0) nul[dn - 1] = 1;   /* nullable bind */
                } while (match(p, TC_TOK_COMMA) && !at(p, close));
            }
            expect(p, close, "expected closing bracket in destructuring");
            if (dn) {
                v.delems = nm; v.delemlens = ln; v.dfields = fnm; v.dfieldlens = fln;
                v.dnull = nul; v.delemlines = dll;
                v.dvars = tc_arena_alloc(p->arena, sizeof(tc_vardecl) * dn); memset(v.dvars, 0, sizeof(tc_vardecl) * dn);
                v.ndelems = dn; v.drest = rest;
            }
        } else if (at(p, TC_TOK_IDENT) ||
                   ((nxt(p)->kind == TC_TOK_ASSIGN || nxt(p)->kind == TC_TOK_COLON || nxt(p)->kind == TC_TOK_QUESTION) &&
                    reserved_as_name(p, "a reserved word cannot name a variable"))) {
            v.name = cur(p)->start; v.namelen = (int)cur(p)->len; advance(p);
        } else if (!match(p, TC_TOK_WILDCARD)) {
            perror_at(p, "expected variable name");
        }
        if (match(p, TC_TOK_COLON)) v.type = parse_type(p);
        else if (match(p, TC_TOK_QUESTION)) v.is_nullable = 1;
        if (match(p, TC_TOK_ASSIGN)) v.init = parse_expr_(p);
        LIST_PUSH(p, tmp, n, cap, v);
    } while (match(p, TC_TOK_COMMA));
    *out = tmp; *nout = n;
}

/* ---- statements ------------------------------------------------------- */

static tc_stmt *parse_stmt(tc_parser *p);

static tc_stmt *new_stmt(tc_parser *p, tc_stmt_kind k) {
    tc_stmt *s = tc_arena_alloc(p->arena, sizeof(tc_stmt));
    memset(s, 0, sizeof(*s));
    s->kind = k; s->line = cur(p)->line; s->col = cur(p)->col;
    return s;
}

static tc_stmt *parse_block(tc_parser *p) {
    tc_stmt *b = new_stmt(p, TC_S_BLOCK);
    expect(p, TC_TOK_LBRACE, "expected '{'");
    int nl = nl_set(p, 0);
    tc_stmt **tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        LIST_PUSH(p, tmp, n, cap, parse_stmt(p));
        if (p->pos == before) advance(p);
    }
    p->nl_free = nl;
    expect(p, TC_TOK_RBRACE, "expected '}'");
    b->stmts = tmp; b->nstmts = n;
    return b;
}

static tc_stmt *parse_if_stmt(tc_parser *p) {
    int d0 = p->depth;
    deeper(p);
    tc_stmt *s = new_stmt(p, TC_S_IF);
    advance(p);
    s->cond = parse_expr_(p);
    s->then_s = parse_block(p);
    if (match(p, TC_KW_ELSE)) s->else_s = at(p, TC_KW_IF) ? parse_if_stmt(p) : parse_block(p);
    p->depth = d0;
    return s;
}

static tc_stmt *parse_for_stmt(tc_parser *p) {
    tc_stmt *s = new_stmt(p, TC_S_FOR);
    advance(p);
    if (!at(p, TC_TOK_SEMICOLON)) s->init = parse_stmt(p);
    expect(p, TC_TOK_SEMICOLON, "expected ';' in for");
    if (!at(p, TC_TOK_SEMICOLON)) s->cond = parse_expr_(p);
    expect(p, TC_TOK_SEMICOLON, "expected ';' in for");
    if (!at(p, TC_TOK_LBRACE)) s->update = parse_expr_(p);
    s->then_s = parse_block(p);
    return s;
}

static tc_stmt *parse_foreach_stmt(tc_parser *p) {
    tc_stmt *s = new_stmt(p, TC_S_FOREACH);
    advance(p);
    if (match(p, TC_TOK_LPAREN)) {                /* `(a, b) in co(args)`: a coroutine's tuple results */
        const char **nm = NULL; int *ln = NULL; int n = 0, nmcap = 0, lncap = 0;
        do {
            if (!at(p, TC_TOK_IDENT) && !at(p, TC_TOK_WILDCARD)) { perror_at(p, "expected a name in a foreach tuple binding"); break; }
            LIST_ROOM(p, nm, n, nmcap); LIST_ROOM(p, ln, n, lncap);
            nm[n] = cur(p)->start; ln[n++] = (int)cur(p)->len;
            advance(p);
        } while (match(p, TC_TOK_COMMA));
        expect(p, TC_TOK_RPAREN, "expected ')' to close the foreach tuple binding");
        LIST_ROOM(p, nm, n, nmcap); LIST_ROOM(p, ln, n, lncap);
        s->tnames = nm; s->tlens = ln;
        s->ntnames = n;
        expect(p, TC_KW_IN, "expected 'in' in foreach");
        s->iter = parse_expr_(p);
        s->then_s = parse_block(p);
        return s;
    }
    if (at(p, TC_TOK_IDENT) || at(p, TC_TOK_WILDCARD)) { s->var1 = cur(p)->start; s->var1len = (int)cur(p)->len; s->var1line = cur(p)->line; advance(p); }
    if (match(p, TC_TOK_COMMA)) {                 /* `idx, value in coll` */
        s->var2 = s->var1; s->var2len = s->var1len; s->var2line = s->var1line;
        if (at(p, TC_TOK_IDENT) || at(p, TC_TOK_WILDCARD)) { s->var1 = cur(p)->start; s->var1len = (int)cur(p)->len; s->var1line = cur(p)->line; advance(p); }
        expect(p, TC_KW_IN, "expected 'in' in foreach");
        s->iter = parse_expr_(p);
    } else if (match(p, TC_TOK_COLON)) {          /* range with type annotation */
        s->var1type = parse_type(p);
        expect(p, TC_KW_IN, "expected 'in' in foreach");
        s->is_range = 1; s->iter = parse_expr_(p);
        expect(p, TC_TOK_COMMA, "expected ',' in foreach range");
        s->iter_end = parse_expr_(p);
        if (match(p, TC_TOK_COMMA)) s->iter_step = parse_expr_(p);
    } else {
        expect(p, TC_KW_IN, "expected 'in' in foreach");
        tc_expr *e1 = parse_expr_(p);
        if (match(p, TC_TOK_COMMA)) {             /* range: start, end (, step) */
            s->is_range = 1; s->iter = e1; s->iter_end = parse_expr_(p);
            if (match(p, TC_TOK_COMMA)) s->iter_step = parse_expr_(p);
        } else {
            s->iter = e1;                          /* collection */
        }
    }
    s->then_s = parse_block(p);
    return s;
}

static tc_stmt *parse_match_stmt(tc_parser *p) {
    tc_stmt *s = new_stmt(p, TC_S_MATCH);
    advance(p);
    s->cond = parse_or(p);                        /* target */
    expect(p, TC_TOK_LBRACE, "expected '{' in match");
    tc_scase *tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        tc_scase c; memset(&c, 0, sizeof(c));
        c.pat = parse_or(p);
        tc_expr **alts = NULL; int nalts = 0, altcap = 0;
        while (at(p, TC_TOK_COMMA) && nxt(p)->kind != TC_TOK_RBRACE) {  /* alternatives: `0, 1, 2 { … }` */
            int b2 = p->pos; advance(p);
            if (at(p, TC_KW_IF) || at(p, TC_TOK_LBRACE) || at(p, TC_TOK_FATARROW)) { p->pos = b2; break; }
            tc_expr *ap = parse_or(p);
            if (ap) LIST_PUSH(p, alts, nalts, altcap, ap);
        }
        if (nalts > 0) { c.alts = alts; c.nalts = nalts; }
        if (match(p, TC_KW_IF)) c.guard = parse_or(p);
        if (at(p, TC_TOK_FATARROW)) {
            perror_at(p, "a match statement arm takes a block, not '=>': write 'pat { ... }'");
            advance(p); c.body_expr = parse_expr_(p);
        } else if (at(p, TC_TOK_LBRACE)) c.body_block = parse_block(p);
        else perror_at(p, "expected '{' in match arm");
        LIST_PUSH(p, tmp, n, cap, c);
        match(p, TC_TOK_COMMA);
        if (p->pos == before) advance(p);
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close match");
    s->scases = tmp; s->nscases = n;
    return s;
}

/* `select { v << ch { … } ch >> val { … } _ { … } }` — block arms, no `=>`, commas optional.
 * pat is the channel op: SHL binop `v << ch` (recv, `a`=fresh binding, `b`=chan),
 * SHR binop `ch >> val` (send, `a`=chan, `b`=value), or `_` (default). */
static tc_stmt *parse_select_stmt(tc_parser *p) {
    tc_stmt *s = new_stmt(p, TC_S_SELECT);
    advance(p);   /* 'select' */
    expect(p, TC_TOK_LBRACE, "expected '{' in select");
    tc_scase *tmp = NULL; int n = 0, cap = 0;
    while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
        int before = p->pos;
        tc_scase c; memset(&c, 0, sizeof(c));
        c.pat = parse_select_pat(p);
        if (at(p, TC_TOK_FATARROW)) {                 /* the expression form's arrow: refused, the body still read */
            perror_at(p, "a select statement arm takes a block, not '=>': write 'pat { ... }'");
            advance(p);
            if (at(p, TC_TOK_LBRACE)) c.body_block = parse_block(p);
            else c.body_expr = parse_expr_(p);
        } else if (at(p, TC_TOK_LBRACE)) c.body_block = parse_block(p);   /* `pat { … }` — no arrow, like `match` */
        else perror_at(p, "expected '{' in select arm");
        LIST_PUSH(p, tmp, n, cap, c);
        match(p, TC_TOK_COMMA);
        if (p->pos == before) advance(p);
    }
    expect(p, TC_TOK_RBRACE, "expected '}' to close select");
    s->scases = tmp; s->nscases = n;
    return s;
}

static tc_stmt *parse_stmt_level(tc_parser *p) {
    switch (cur(p)->kind) {
        case TC_TOK_LBRACE: return parse_block(p);
        case TC_KW_BREAK:    { tc_stmt *s = new_stmt(p, TC_S_BREAK); advance(p); return s; }
        case TC_KW_CONTINUE: { tc_stmt *s = new_stmt(p, TC_S_CONTINUE); advance(p); return s; }
        case TC_KW_FOR:      return parse_for_stmt(p);
        case TC_KW_FOREACH:  return parse_foreach_stmt(p);
        case TC_KW_MATCH:    return parse_match_stmt(p);
        case TC_KW_DO: {
            tc_stmt *s = new_stmt(p, TC_S_DOWHILE); advance(p);
            s->then_s = parse_block(p);
            if (match(p, TC_KW_WHILE)) { s->cond = parse_expr_(p); return s; }
            perror_at(p, "expected 'while' after a 'do' block");
            s->kind = TC_S_BLOCK; s->stmts = s->then_s->stmts; s->nstmts = s->then_s->nstmts;
            return s;
        }
        case TC_KW_FN: case TC_KW_CFN:
            if (nxt(p)->kind == TC_TOK_IDENT) {        /* nested function declaration */
                tc_stmt *s = new_stmt(p, TC_S_FNDECL); s->fndecl = parse_decl(p); return s;
            }
            { tc_stmt *s = new_stmt(p, TC_S_EXPR); s->expr = parse_expr_(p); return s; } /* lambda */
        case TC_KW_SELECT: return parse_select_stmt(p);
        case TC_KW_WITH: { tc_stmt *s = new_stmt(p, TC_S_EXPR); s->expr = parse_with(p); return s; }
        case TC_KW_WHEN: { tc_stmt *s = new_stmt(p, TC_S_EXPR); s->expr = parse_when(p); return s; }
        case TC_KW_LET: {
            tc_stmt *s = new_stmt(p, TC_S_LET); advance(p);
            if (at(p, TC_KW_LOCAL)) perror_at(p, "'local' applies to module-level declarations, not to a local variable");
            parse_vardecls(p, &s->vars, &s->nvars); return s;
        }
        case TC_KW_RETURN: {
            tc_stmt *s = new_stmt(p, TC_S_RETURN); advance(p);
            if (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF) && cur(p)->line == s->line) s->expr = parse_expr_(p);
            return s;
        }
        case TC_KW_IF: return parse_if_stmt(p);
        case TC_KW_WHILE: {
            tc_stmt *s = new_stmt(p, TC_S_WHILE); advance(p);
            s->cond = parse_expr_(p); s->then_s = parse_block(p); return s;
        }
        default: {
            tc_stmt *s = new_stmt(p, TC_S_EXPR);
            int leftover = 0;
            const tc_token *before = p->pos > 0 ? &p->toks[p->pos - 1] : NULL;
            for (int i = 0; before && i < p->ndiags && !leftover; i++)
                leftover = !p->diags[i].warn && p->diags[i].line == before->line && p->diags[i].col == before->col;
            s->expr = parse_expr_(p);
            if (leftover) {
                tc_expr *e = new_expr(p, TC_E_ERROR);
                e->line = s->expr ? s->expr->line : e->line; e->col = s->expr ? s->expr->col : e->col;
                s->expr = e;
            }
            return s;
        }
    }
}

static tc_stmt *parse_stmt(tc_parser *p) {
    int d0 = p->depth;
    deeper(p);
    tc_stmt *s = parse_stmt_level(p);
    p->depth = d0;
    return s;
}

/* ---- declarations / module -------------------------------------------- */

static tc_decl *new_decl(tc_parser *p, tc_decl_kind k) {
    tc_decl *d = tc_arena_alloc(p->arena, sizeof(tc_decl));
    memset(d, 0, sizeof(*d));
    d->kind = k; d->line = cur(p)->line; d->col = cur(p)->col;
    return d;
}

static tc_decl *parse_import(tc_parser *p) {
    tc_decl *d = new_decl(p, TC_D_IMPORT);
    advance(p);                               /* from */
    char path[512]; int pl = 0;
    while (TC_TOK_IS_WORD(cur(p)->kind)) {          /* a segment is a file name — keywords included */
        int sl = (int)cur(p)->len;
        if (!tc_manifest_is_identifier(cur(p)->start, (size_t)sl)) perror_at(p, "a module path name must be an identifier");
        if (pl + sl + 1 < (int)sizeof path) { memcpy(path + pl, cur(p)->start, (size_t)sl); pl += sl; }
        advance(p);
        if (!at(p, TC_TOK_DOT)) break;
        if (pl + 1 < (int)sizeof path) path[pl++] = '.';
        advance(p);
    }
    d->import_path = tc_arena_strndup(p->arena, path, (size_t)pl); d->import_pathlen = pl;
    if (at_word(p, "import", 6)) advance(p);
    else { perror_at(p, "expected 'import'"); d->import_path = NULL; d->import_pathlen = 0; return d; }
    if (match(p, TC_TOK_STAR)) d->import_all = 1;
    else {
        tc_import_item *items = NULL; int ni = 0, icap = 0;
        do {
            const char *nm = NULL, *al = NULL, *path = NULL; int nml = 0, all = 0, pl2 = 0;
            if (at(p, TC_TOK_IDENT)) { nm = path = cur(p)->start; nml = pl2 = (int)cur(p)->len; advance(p); }
            while (at(p, TC_TOK_DOT)) {           /* dotted item: the FINAL segment is the bound name */
                advance(p);
                if (at(p, TC_TOK_IDENT)) { nm = cur(p)->start; nml = (int)cur(p)->len; pl2 = (int)(nm + nml - path); advance(p); }
            }
            if (match(p, TC_KW_AS)) { if (at(p, TC_TOK_IDENT)) { al = cur(p)->start; all = (int)cur(p)->len; advance(p); } }
            if (nm) {
                tc_import_item it; memset(&it, 0, sizeof it);
                it.path = path; it.pathlen = pl2;
                it.name = nm; it.namelen = nml; it.alias = al; it.aliaslen = all;
                LIST_PUSH(p, items, ni, icap, it);
            }
        } while (match(p, TC_TOK_COMMA));
        if (ni > 0) { d->imports = items; d->nimports = ni; }
    }
    return d;
}

static tc_decl *parse_decl(tc_parser *p) {
    if (at_word(p, "from", 4) && TC_TOK_IS_WORD(nxt(p)->kind)) {
        if (p->ns_depth) perror_at(p, "a namespace holds no imports: imports belong to the module");
        return parse_import(p);
    }

    int is_local = match(p, TC_KW_LOCAL);

    if (at(p, TC_KW_FN) || at(p, TC_KW_CFN)) {
        tc_decl *d = new_decl(p, TC_D_FN);
        d->is_local = is_local; d->is_cfn = at(p, TC_KW_CFN);
        advance(p);
        if (at(p, TC_TOK_IDENT)) { d->name = cur(p)->start; d->namelen = (int)cur(p)->len; advance(p); }
        else perror_at(p, "expected function name");
        parse_generics(p, &d->generics, &d->ngenerics);
        d->opcons = p->gen_opcons; d->nopcons = p->gen_nopcons;   /* `|| <expr> -> R` constraints */
        parse_params(p, &d->params, &d->nparams, &d->rest_bad);
        if (match(p, TC_TOK_ARROW)) { d->ret = parse_rettype(p); d->ret_const = take_bare_const(p); }
        if (match(p, TC_TOK_ASSIGN)) d->body_expr = parse_expr_(p);
        else if (at(p, TC_TOK_LBRACE)) d->body_block = parse_block(p);
        else perror_at(p, "expected '=' or '{' for function body");
        return d;
    }
    if (at(p, TC_KW_TYPE)) {
        tc_decl *d = new_decl(p, TC_D_TYPE); d->is_local = is_local;
        advance(p);
        if (at(p, TC_TOK_IDENT)) { d->name = cur(p)->start; d->namelen = (int)cur(p)->len; advance(p); }
        else perror_at(p, "expected type name");
        parse_generics(p, &d->generics, &d->ngenerics);
        d->opcons = p->gen_opcons; d->nopcons = p->gen_nopcons;   /* a class's `|| (T + T) -> T` constraints */
        expect(p, TC_TOK_ASSIGN, "expected '=' in type declaration");
        p->opaque_top = at(p, TC_KW_OPAQUE); p->opaque_top_node = NULL;
        d->aliased = parse_type(p);
        p->opaque_top = 0;
        if (p->opaque_top_node && d->aliased != p->opaque_top_node) p->opaque_top_node->opaque_named = 0;
        p->opaque_top_node = NULL;
        return d;
    }
    if (at(p, TC_KW_LET)) {
        if (is_local) perror_at(p, "'local' is written after 'let', once per name: 'let local const X'");
        tc_decl *d = new_decl(p, TC_D_LET);
        advance(p);
        parse_vardecls(p, &d->vars, &d->nvars);
        return d;
    }
    if (at(p, TC_KW_NAMESPACE)) {
        tc_decl *d = new_decl(p, TC_D_NAMESPACE); d->is_local = is_local;
        advance(p);
        if (at(p, TC_TOK_IDENT)) { d->name = cur(p)->start; d->namelen = (int)cur(p)->len; advance(p); }
        match(p, TC_TOK_ASSIGN);
        expect(p, TC_TOK_LBRACE, "expected '{' in namespace");
        tc_decl **tmp = NULL; int n = 0, cap = 0;
        p->ns_depth++;
        int d0 = p->depth;
        deeper(p);
        while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
            int before = p->pos;
            tc_decl *sd = parse_decl(p);
            if (sd && sd->kind != TC_D_IMPORT) LIST_PUSH(p, tmp, n, cap, sd);
            if (p->pos == before) advance(p);
        }
        p->ns_depth--;
        p->depth = d0;
        expect(p, TC_TOK_RBRACE, "expected '}' to close namespace");
        d->subdecls = tmp; d->nsubdecls = n;
        for (int i = 0; i < n; i++) if (tmp[i]) tmp[i]->parent_ns = d;   /* every member knows its namespace: program names
                                                                            * are dotted paths, bodies resolve through it */
        return d;
    }
    if (at(p, TC_KW_EXTERN)) {
        tc_decl *d = new_decl(p, TC_D_EXTERN); d->is_local = is_local;
        advance(p);
        if (at(p, TC_TOK_IDENT)) { d->name = cur(p)->start; d->namelen = (int)cur(p)->len; advance(p); }
        if (at_word(p, "from", 4)) advance(p); else perror_at(p, "expected 'from' in extern");
        if (at(p, TC_TOK_STR)) {                             /* library name → stored in import_path (FFI table) */
            d->import_path = cur(p)->len >= 2 ? cur(p)->start + 1 : cur(p)->start;   /* strip quotes */
            d->import_pathlen = cur(p)->len >= 2 ? (int)cur(p)->len - 2 : 0;
            advance(p);
        }
        match(p, TC_TOK_ASSIGN);
        expect(p, TC_TOK_LBRACE, "expected '{' in extern");
        tc_method *mtmp = NULL; int mn = 0, mcap = 0;
        while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
            int before = p->pos;
            tc_method m; memset(&m, 0, sizeof(m));
            if (parse_method(p, &m, 1)) LIST_PUSH(p, mtmp, mn, mcap, m);
            else perror_at(p, "expected function header in extern");
            if (p->pos == before) advance(p);
        }
        expect(p, TC_TOK_RBRACE, "expected '}' to close extern");
        if (mn) { d->methods = mtmp; d->nmethods = mn; }
        return d;
    }
    if (at(p, TC_KW_PROTOTYPE)) {
        tc_decl *d = new_decl(p, TC_D_PROTOTYPE);
        advance(p);
        match(p, TC_KW_FOR);
        if (at(p, TC_TOK_IDENT) || at(p, TC_KW_STRING) || at(p, TC_KW_CORO) ||   /* builtin receivers are keywords */
            at(p, TC_KW_CHANNEL) || at(p, TC_KW_SENDER) || at(p, TC_KW_RECEIVER) || at(p, TC_KW_INBOX) || at(p, TC_KW_PROCESS))
            { d->name = cur(p)->start; d->namelen = (int)cur(p)->len; advance(p); }
        parse_generics(p, &d->generics, &d->ngenerics);
        expect(p, TC_TOK_LBRACE, "expected '{' in prototype");
        tc_method *mtmp = NULL; int mn = 0, mcap = 0;
        while (!at(p, TC_TOK_RBRACE) && !at(p, TC_TOK_EOF)) {
            int before = p->pos;
            tc_method m; memset(&m, 0, sizeof(m));
            if (at(p, TC_TOK_IDENT) && nxt(p)->kind == TC_TOK_COLON) {   /* `name: type` — builtin property member */
                m.name = cur(p)->start; m.namelen = (int)cur(p)->len;
                m.line = cur(p)->line; m.col = cur(p)->col;
                advance(p); advance(p);
                m.ret = parse_type(p); m.is_property = 1;
                LIST_PUSH(p, mtmp, mn, mcap, m);
                continue;
            }
            m.is_override = match(p, TC_KW_OVERRIDE);
            m.is_local = match(p, TC_KW_LOCAL);
            m.is_static = match(p, TC_KW_STATIC);
            if (parse_method(p, &m, 0)) { LIST_PUSH(p, mtmp, mn, mcap, m); match(p, TC_TOK_COMMA); }
            else not_a_member(p, "expected a method in prototype");
            if (p->pos == before) advance(p);
        }
        expect(p, TC_TOK_RBRACE, "expected '}' to close prototype");
        if (mn) { d->methods = mtmp; d->nmethods = mn; }
        return d;
    }

    if (at(p, TC_KW_RETURN))
        perror_at(p, "'return' is not allowed at module level - only inside a function");
    else
        perror_at(p, "expected a top-level declaration");
    tc_decl *d = new_decl(p, TC_D_ERROR);
    advance(p);                                   /* consume the offending token, then resync to the next decl */
    int bdepth = 0;                               /* skip the bad declaration's body (balanced braces) so later decls still parse */
    while (!at(p, TC_TOK_EOF)) {
        tc_token_kind k = cur(p)->kind;
        if (k == TC_TOK_LBRACE) { bdepth++; advance(p); continue; }
        if (k == TC_TOK_RBRACE) { if (bdepth > 0) { bdepth--; advance(p); if (bdepth == 0) break; continue; } break; }
        if (bdepth == 0 && (k == TC_KW_FN || k == TC_KW_CFN || k == TC_KW_TYPE || k == TC_KW_LET ||
                            k == TC_KW_NAMESPACE || k == TC_KW_EXTERN ||
                            k == TC_KW_PROTOTYPE || k == TC_KW_LOCAL)) break;
        advance(p);
    }
    return d;
}

static void hoist_namespace_types(tc_parser *p, tc_decl *ns, tc_decl ***out, int *n, int *cap) {
    for (int k = 0; k < ns->nsubdecls; k++) {
        tc_decl *sd = ns->subdecls[k];
        if (!sd) continue;
        if (sd->kind == TC_D_NAMESPACE) { hoist_namespace_types(p, sd, out, n, cap); continue; }
        if ((sd->kind != TC_D_TYPE && sd->kind != TC_D_PROTOTYPE) || !sd->name) continue;
        /* a `prototype Pt { … }` beside `type Pt` follows the same rule, so it keeps matching its
         * (now dotted) target by full name */
        sd->basenamelen = sd->namelen;
        sd->name = tc_decl_dotted_name(p->arena, ns, sd->name, sd->namelen, &sd->namelen);
        sd->parent_ns = ns;                                          /* its bodies still see the namespace's members */
        LIST_PUSH(p, *out, *n, *cap, sd);
    }
}

static void parsed_method_owners(tc_decl *d) {
    if (!d) return;
    for (int i = 0; i < d->nmethods; i++)
        d->methods[i].lexical_owner = d;
    if (d->kind == TC_D_TYPE && d->aliased) {
        for (int i = 0; i < d->aliased->nmethods; i++)
            d->aliased->methods[i].lexical_owner = d;
    }
    for (int i = 0; i < d->nsubdecls; i++)
        parsed_method_owners(d->subdecls[i]);
}

/* The token after the top-level declaration that starts at `start`: its brackets balanced, it ends
 * with a `}` that closes its line, or before a declaration keyword that starts a line. */
static int decl_end(tc_parser *p, int start) {
    int depth = 0;
    for (int i = start + 1; i < p->ntoks; i++) {
        const tc_token *t = &p->toks[i];
        tc_token_kind k = t->kind;
        int line_start = t->line != p->toks[i - 1].line;
        if (k == TC_TOK_EOF) return i;
        if (k == TC_TOK_LPAREN || k == TC_TOK_LBRACKET || k == TC_TOK_LBRACE) depth++;
        else if (k == TC_TOK_RPAREN || k == TC_TOK_RBRACKET || k == TC_TOK_RBRACE) {
            if (depth > 0) depth--;
            if (depth == 0 && k == TC_TOK_RBRACE && p->toks[i + 1].line != t->line) return i + 1;
        } else if (depth == 0 && line_start &&
                   (k == TC_KW_FN || k == TC_KW_CFN || k == TC_KW_TYPE || k == TC_KW_LET || k == TC_KW_NAMESPACE ||
                    k == TC_KW_EXTERN || k == TC_KW_PROTOTYPE || k == TC_KW_LOCAL))
            return i;
    }
    return p->ntoks - 1;
}

tc_module *tc_parse_module(tc_parser *p) {
    tc_module *m = tc_arena_alloc(p->arena, sizeof(tc_module));
    memset(m, 0, sizeof(*m));
    tc_decl **tmp = NULL; int n = 0, cap = 0, declared = 0;
    while (!at(p, TC_TOK_EOF)) {
        int before = p->pos;
        int is_import = at_word(p, "from", 4) && TC_TOK_IS_WORD(nxt(p)->kind);
        if (is_import && declared) perror_at(p, "imports come first in a file: this import follows a declaration");
        LIST_PUSH(p, tmp, n, cap, parse_decl(p));
        if (is_import && declared && tmp[n - 1]) tmp[n - 1]->import_refused = 1;
        if (p->too_deep) {                       /* TCE12007: the declaration is dropped, the next one is parsed */
            p->pos = before;
            tmp[n - 1] = new_decl(p, TC_D_ERROR);
            p->pos = decl_end(p, before);
            p->too_deep = 0;
        }
        if (!is_import && tmp[n - 1] && tmp[n - 1]->kind != TC_D_ERROR) declared = 1;
        if (p->pos == before) advance(p);
    }
    /* Types declared inside namespaces become MODULE declarations under their dotted path
     * (`Counter.Tally`): every module-level walk — checking bodies, coloring, layouts, lowering —
     * then sees them like any top-level type, while the namespace keeps them as members for path
     * resolution (`new Counter.Tally()`, `Season.Kind.Spring`) through tc_decl_basename. */
    for (int i = 0; i < n; i++) if (tmp[i] && tmp[i]->kind == TC_D_NAMESPACE) hoist_namespace_types(p, tmp[i], &tmp, &n, &cap);
    if (p->uses_shared) {                                /* `shared` / `when` lower onto std.concurrent.shared */
        tc_decl *imp = new_decl(p, TC_D_IMPORT);
        imp->import_path = "std.concurrent.shared"; imp->import_pathlen = 21;
        imp->import_all = 1; imp->import_implicit = 1;
        LIST_ROOM(p, tmp, n, cap);
        memmove(tmp + 1, tmp, sizeof(tc_decl *) * (size_t)n); tmp[0] = imp; n++;
    }
    m->decls = tmp; m->ndecls = n;
    for (int i = 0; i < n; i++) parsed_method_owners(m->decls[i]);
    if (p->nopaques) {
        m->opaques = tc_arena_alloc(p->arena, sizeof(tc_type *) * (size_t)p->nopaques);
        memcpy(m->opaques, p->opaques, sizeof(tc_type *) * (size_t)p->nopaques);
        m->nopaques = p->nopaques;
    }
    free(p->opaques); p->opaques = NULL; p->nopaques = p->opaques_cap = 0;
    m->diags = p->diags; m->ndiags = p->ndiags; m->diag_cap = p->diag_cap;
    parse_print(p);
    return m;
}
