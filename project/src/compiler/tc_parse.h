/**
 * tc_parse.h - Recursive-descent / precedence-climbing parser for Type-C.
 *
 * The parser lexes the whole buffer into an arena-backed token array up front,
 * then walks it: type expressions, the expression precedence ladder, statements
 * and declarations.
 */

#ifndef TC_PARSE_H
#define TC_PARSE_H

#include <stddef.h>

#include "tc_arena.h"
#include "tc_ast.h"
#include "tc_diag_table.h"
#include "tc_token.h"

typedef struct tc_parser {
    tc_token   *toks; int ntoks; int pos;
    tc_arena   *arena;
    const char *path;
    int         errors;
    tc_diag    *diags; int ndiags, diag_cap;   /* diagnostics copied to the module */
    int         quiet;                         /* 1: the caller prints the records */
    tc_opcon   *gen_opcons; int gen_nopcons;   /* operator constraints from the last parse_generics */
    int         bare_const;                    /* the last parse_rettype read `-> const` with no type */
    int         uses_shared;                   /* `shared` / `when` seen: the module imports std.concurrent.shared */
    int         ns_depth;                      /* namespace bodies being parsed */
    int         opaque_top;                    /* the next `opaque` is the whole body of a type declaration */
    tc_type    *opaque_top_node;               /* the `opaque` that took opaque_top */
    tc_type   **opaques; int nopaques, opaques_cap;   /* every `opaque` parsed so far */
    int         nl_free;                       /* 1: inside parentheses, brackets or a struct literal, where a
                                                * line break does not end the expression */
    int         depth;                         /* nesting levels open (TC_PARSE_MAX_DEPTH) */
    int         too_deep;                      /* 1: the limit was passed; the declaration is skipped */
} tc_parser;

/* Nesting deeper than this is TCE12007: every later stage recurses as deep as the source nests. */
#define TC_PARSE_MAX_DEPTH 3000

/* Add a record to a module's list, copying it into `arena`. */
void tc_module_add_diag(tc_arena *arena, tc_module *m, const tc_diag *d);

/* Initialise: lexes [src,src+len) into the arena. */
void tc_parser_init(tc_parser *p, tc_arena *arena, const char *path,
                    const char *src, size_t len);

/* Parse a single expression (followed by EOF). Returns an AST (never NULL;
 * may be a TC_E_ERROR node). Increments p->errors on problems. */
tc_expr *tc_parse_expr(tc_parser *p);

/* Parse a single type expression (followed by EOF). */
tc_type *tc_parse_type_toplevel(tc_parser *p);

/* Parse a whole module (sequence of top-level declarations). */
tc_module *tc_parse_module(tc_parser *p);

#endif /* TC_PARSE_H */
