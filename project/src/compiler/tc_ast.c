/**
 * tc_ast.c - AST pretty-printers (S-expression form) for debugging.
 */

#include "tc_ast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char tc_kw_shared_type[] = "Shared";
const char tc_kw_shared_spawn[] = "__sharedSpawn";

/* The value of an integer literal's text, `_` skipped. Returns 0 when it needs more than 64 bits. */
int tc_int_literal_value(const char *t, uint64_t *out) {
    unsigned base = 10;
    int fits = 1;
    uint64_t v = 0;
    if (t[0] == '0' && t[1]) {
        char p = t[1] | 0x20;
        base = p == 'x' ? 16 : p == 'b' ? 2 : p == 'o' ? 8 : 10;
        if (base != 10) t += 2;
    }
    for (; *t; t++) {
        unsigned char c = (unsigned char)*t;
        if (c == '_') continue;
        unsigned d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10u : c >= 'A' && c <= 'F' ? c - 'A' + 10u : base;
        if (d >= base) break;
        if (v > (UINT64_MAX - d) / base) fits = 0;
        v = v * base + d;
    }
    *out = v;
    return fits;
}

uint64_t tc_int_literal(const char *t) {
    uint64_t v = 0;
    if (t) tc_int_literal_value(t, &v);
    return v;
}

static int enum_case_literal(const tc_expr *value, tc_enum_value *out) {
    const tc_expr *lit = value;
    int negative = 0;
    if (lit && lit->kind == TC_E_UNARY && lit->op == TC_TOK_MINUS) { negative = 1; lit = lit->a; }
    if (!lit || lit->kind != TC_E_INT) return 0;
    uint64_t magnitude = 0;
    int fits = tc_int_literal_value(lit->tok.start, &magnitude);
    if (negative && magnitude == 0) negative = 0;
    *out = (tc_enum_value){ negative, !fits, magnitude };
    return 1;
}

void tc_enum_values(const tc_type *et, tc_enum_value *out) {
    tc_enum_value previous = { 0, 0, 0 };
    for (int i = 0; i < et->necases; i++) {
        tc_enum_value v;
        if (!enum_case_literal(et->ecases[i].value, &v)) {
            v = previous;
            if (i == 0) v = (tc_enum_value){ 0, 0, 0 };
            else if (v.negative) { v.magnitude--; if (!v.magnitude) v.negative = 0; }
            else if (v.magnitude == UINT64_MAX) v.overflow = 1;
            else v.magnitude++;
        }
        out[i] = previous = v;
    }
}

int tc_enum_value_compare(tc_enum_value a, tc_enum_value b) {
    if (a.negative != b.negative) return a.negative ? -1 : 1;
    if (a.magnitude == b.magnitude) return 0;
    int above = a.magnitude > b.magnitude;
    return a.negative ? (above ? -1 : 1) : (above ? 1 : -1);
}

int tc_enum_signed(const tc_type *et) {
    if (et->enc == TC_KW_INT) return 1;
    if (et->enc) return 0;
    for (int i = 0; i < et->necases; i++) {
        tc_enum_value v;
        if (enum_case_literal(et->ecases[i].value, &v) && v.negative) return 1;
    }
    return 0;
}

double tc_float_literal(const char *t, uint32_t len) {
    char local[128], *buf = len < sizeof local ? local : malloc(len + 1u);
    if (!buf) abort();
    uint32_t n = 0;
    for (uint32_t i = 0; i < len; i++) if (t[i] != '_') buf[n++] = t[i];
    buf[n] = 0;
    double v = strtod(buf, NULL);
    if (buf != local) free(buf);
    return v;
}

static const char *op_name(tc_token_kind op) {
    if (op == TC_OP_SHR) return ">>";
    return tc_token_kind_name(op);
}

static void pad(int n) { for (int i = 0; i < n; i++) putchar(' '); }

void tc_type_print(const tc_type *t) {
    if (!t) { printf("<null-type>"); return; }
    switch (t->kind) {
        case TC_T_NAME:
            printf("%.*s", t->namelen, t->name);
            if (t->ngargs) {
                printf("<");
                for (int i = 0; i < t->ngargs; i++) {
                    if (i) printf(", ");
                    tc_type_print(t->gargs[i]);
                }
                printf(">");
            }
            break;
        case TC_T_ARRAY:    tc_type_print(t->of); printf("[]"); break;
        case TC_T_NULLABLE: tc_type_print(t->of); printf("?");  break;
        case TC_T_TUPLE:
            printf("(");
            for (int i = 0; i < t->nlist; i++) { if (i) printf(", "); tc_type_print(t->list[i]); }
            printf(")");
            break;
        case TC_T_UNION:
            for (int i = 0; i < t->nlist; i++) { if (i) printf(" | "); tc_type_print(t->list[i]); }
            break;
        case TC_T_JOIN:
            for (int i = 0; i < t->nlist; i++) { if (i) printf(" & "); tc_type_print(t->list[i]); }
            break;
        case TC_T_FN:
            printf("%s(", t->is_coro ? "coro" : t->is_cfn ? "cfn" : "fn");
            for (int i = 0; i < t->nlist; i++) { if (i) printf(", "); tc_type_print(t->list[i]); }
            printf(")");
            if (t->ret) { printf(" -> "); tc_type_print(t->ret); }
            break;
        case TC_T_STRUCT:    printf("struct{%d fields}", t->nfields); break;
        case TC_T_VARIANT:   printf("variant{%d ctors}", t->nctors); break;
        case TC_T_ENUM:      printf("enum{%d cases}", t->necases); break;
        case TC_T_INTERFACE: printf("interface{%d methods}", t->nmethods); break;
        case TC_T_CLASS:     printf("class{%d attrs, %d methods}", t->nattrs, t->nmethods); break;
        case TC_T_IMPL:      printf("impl{%d attrs, %d methods}", t->nattrs, t->nmethods); break;
        case TC_T_OPAQUE:    printf("opaque%s", t->is_ptr ? "<ptr>" : ""); break;
        case TC_T_STRENUM:   printf("strenum{%d}", t->nsenum); break;
        case TC_T_GUARD:     printf("%.*s is ", t->namelen, t->name); tc_type_print(t->of); break;
        case TC_T_CONST:     printf("const "); tc_type_print(t->of); break;
        default: printf("<err-type>"); break;
    }
}

void tc_expr_print(const tc_expr *e, int indent) {
    pad(indent);
    if (!e) { printf("<null>\n"); return; }
    switch (e->kind) {
        case TC_E_INT:    printf("int %.*s\n", (int)e->tok.len, e->tok.start); break;
        case TC_E_FLOAT:  printf("f32 %.*s\n", (int)e->tok.len, e->tok.start); break;
        case TC_E_DOUBLE: printf("f64 %.*s\n", (int)e->tok.len, e->tok.start); break;
        case TC_E_STR:    printf("str %.*s\n", (int)e->tok.len, e->tok.start); break;
        case TC_E_BINSTR: printf("binstr %.*s\n", (int)e->tok.len, e->tok.start); break;
        case TC_E_BOOL:   printf("bool %.*s\n", (int)e->tok.len, e->tok.start); break;
        case TC_E_NULL:        printf("null\n"); break;
        case TC_E_THIS:        printf("this\n"); break;
        case TC_E_WILDCARD:    printf("_\n"); break;
        case TC_E_UNREACHABLE: printf("unreachable\n"); break;
        case TC_E_IDENT:
            printf("ident %.*s", e->namelen, e->name);
            if (e->ntlist) { printf("<"); for (int i = 0; i < e->ntlist; i++) { if (i) printf(", "); tc_type_print(e->tlist[i]); } printf(">"); }
            printf("\n");
            break;

        case TC_E_UNARY:
            printf("unary %s\n", op_name(e->op)); tc_expr_print(e->a, indent + 2); break;
        case TC_E_POSTOP:
            printf("postop %s\n", op_name(e->op)); tc_expr_print(e->a, indent + 2); break;
        case TC_E_DENULL:
            printf("denull!\n"); tc_expr_print(e->a, indent + 2); break;
        case TC_E_BINARY:
            printf("binary %s\n", op_name(e->op));
            tc_expr_print(e->a, indent + 2); tc_expr_print(e->b, indent + 2); break;
        case TC_E_ASSIGN:
            printf("assign %s\n", op_name(e->op));
            tc_expr_print(e->a, indent + 2); tc_expr_print(e->b, indent + 2); break;

        case TC_E_CALL:
            printf(e->op == TC_TOK_QUESTION ? "call?" : "call");
            if (e->ntlist) { printf("<"); for (int i = 0; i < e->ntlist; i++) { if (i) printf(", "); tc_type_print(e->tlist[i]); } printf(">"); }
            printf("\n");
            tc_expr_print(e->a, indent + 2);
            for (int i = 0; i < e->nlist; i++) { pad(indent + 2); printf("arg:\n"); tc_expr_print(e->list[i], indent + 4); }
            break;
        case TC_E_INDEX:
            printf("index\n"); tc_expr_print(e->a, indent + 2);
            for (int i = 0; i < e->nlist; i++) { pad(indent + 2); printf("idx:\n"); tc_expr_print(e->list[i], indent + 4); }
            break;
        case TC_E_MEMBER:
            printf("member %s%.*s\n", e->op == TC_TOK_QDOT ? "?." : ".", e->namelen, e->name);
            tc_expr_print(e->a, indent + 2);
            break;

        case TC_E_IS:
            printf("is "); tc_type_print(e->type); printf("\n"); tc_expr_print(e->a, indent + 2); break;
        case TC_E_CAST:
            printf("cast %s ", e->cast_op == TC_CAST_AS ? "as" : "as?");
            tc_type_print(e->type); printf("\n"); tc_expr_print(e->a, indent + 2); break;

        case TC_E_TUPLE:
            printf("tuple\n");
            for (int i = 0; i < e->nlist; i++) tc_expr_print(e->list[i], indent + 2);
            break;
        case TC_E_ARRAY:
            printf("array\n");
            for (int i = 0; i < e->nlist; i++) tc_expr_print(e->list[i], indent + 2);
            break;
        case TC_E_STRUCT:
            printf("struct%s\n", e->fnames ? " (named)" : "");
            for (int i = 0; i < e->nlist; i++) {
                if (e->fnames && e->fnames[i]) { pad(indent + 2); printf("%.*s:\n", e->fnamelens[i], e->fnames[i]); }
                tc_expr_print(e->list[i], indent + 4);
            }
            break;
        case TC_E_IF:
            printf("if-expr\n");
            pad(indent + 2); printf("cond:\n"); tc_expr_print(e->a, indent + 4);
            pad(indent + 2); printf("then:\n"); tc_expr_print(e->b, indent + 4);
            if (e->c) { pad(indent + 2); printf("else:\n"); tc_expr_print(e->c, indent + 4); }
            break;
        case TC_E_MATCH:
            printf("match\n");
            pad(indent + 2); printf("target:\n"); tc_expr_print(e->a, indent + 4);
            for (int i = 0; i < e->ncases; i++) {
                pad(indent + 2); printf("case:\n");
                pad(indent + 4); printf("pat:\n"); tc_expr_print(e->cases[i].pat, indent + 6);
                if (e->cases[i].guard) { pad(indent + 4); printf("guard:\n"); tc_expr_print(e->cases[i].guard, indent + 6); }
                pad(indent + 4); printf("body:\n"); tc_expr_print(e->cases[i].body, indent + 6);
            }
            break;
        case TC_E_NEW:
            printf("new");
            if (e->type) { printf(" "); tc_type_print(e->type); }
            printf("\n");
            for (int i = 0; i < e->nlist; i++) { pad(indent + 2); printf("arg:\n"); tc_expr_print(e->list[i], indent + 4); }
            break;
        case TC_E_LAMBDA:
            printf("lambda %s(%d params)", e->is_cfn ? "cfn" : "fn", e->nparams);
            if (e->type) { printf(" -> "); tc_type_print(e->type); }
            printf("\n");
            if (e->a) tc_expr_print(e->a, indent + 2);
            else if (e->block) tc_stmt_print(e->block, indent + 2);
            break;
        case TC_E_CHANNEL:
            printf("channel<"); tc_type_print(e->type); printf(">\n");
            if (e->a) { pad(indent + 2); printf("capacity:\n"); tc_expr_print(e->a, indent + 4); }
            break;
        case TC_E_SPAWN:
            printf("spawn%s\n", e->mode == 1 ? ".link" : e->mode == 2 ? ".monitor" : "");
            tc_expr_print(e->a, indent + 2); break;
        case TC_E_WITH:
            printf("with send\n"); tc_expr_print(e->a, indent + 2); tc_expr_print(e->b, indent + 2); break;
        case TC_E_WHEN:
            printf("when%s\n", e->mode ? " =>" : "");
            tc_expr_print(e->a, indent + 2);
            tc_expr_print(e->b, indent + 2); break;
        case TC_E_YIELD:
            printf("yield\n");
            if (e->a) tc_expr_print(e->a, indent + 2);
            break;
        case TC_E_THROW:     printf("throw\n"); tc_expr_print(e->a, indent + 2); break;
        case TC_E_COROUTINE: printf("coro\n"); tc_expr_print(e->a, indent + 2); break;
        case TC_E_DO:        printf("do\n"); tc_stmt_print(e->block, indent + 2); break;
        case TC_E_LETIN:
            printf("let-in\n");
            if (e->block) tc_stmt_print(e->block, indent + 2);
            pad(indent + 2); printf("body:\n"); tc_expr_print(e->a, indent + 4);
            break;
        case TC_E_SELECT:    printf("select { … }\n"); break;
        default: printf("<err>\n"); break;
    }
}

static void print_vardecl(const tc_vardecl *v, int indent) {
    pad(indent);
    printf("var %s%s", v->is_local ? "local " : "", v->is_const ? "const " : "");
    if (v->dkind) {
        printf("%c", v->dkind);
        for (int i = 0; i < v->ndelems; i++) { if (i) printf(", "); printf("%.*s", v->delemlens[i], v->delems[i]); }
        printf("%c", v->dkind == '[' ? ']' : v->dkind == '{' ? '}' : ')');
    } else {
        printf("%.*s", v->namelen, v->name);
    }
    if (v->type) { printf(": "); tc_type_print(v->type); }
    else if (v->is_nullable) printf("?");
    printf("\n");
    if (v->init) tc_expr_print(v->init, indent + 2);
}

void tc_stmt_print(const tc_stmt *s, int indent) {
    pad(indent);
    if (!s) { printf("<null-stmt>\n"); return; }
    switch (s->kind) {
        case TC_S_BLOCK:
            printf("block\n");
            for (int i = 0; i < s->nstmts; i++) tc_stmt_print(s->stmts[i], indent + 2);
            break;
        case TC_S_LET:
            printf("let\n");
            for (int i = 0; i < s->nvars; i++) print_vardecl(&s->vars[i], indent + 2);
            break;
        case TC_S_RETURN:
            printf("return\n");
            if (s->expr) tc_expr_print(s->expr, indent + 2);
            break;
        case TC_S_EXPR:
            printf("expr\n");
            tc_expr_print(s->expr, indent + 2);
            break;
        case TC_S_IF:
            printf("if\n");
            pad(indent + 2); printf("cond:\n"); tc_expr_print(s->cond, indent + 4);
            pad(indent + 2); printf("then:\n"); tc_stmt_print(s->then_s, indent + 4);
            if (s->else_s) { pad(indent + 2); printf("else:\n"); tc_stmt_print(s->else_s, indent + 4); }
            break;
        case TC_S_WHILE:
            printf("while\n");
            pad(indent + 2); printf("cond:\n"); tc_expr_print(s->cond, indent + 4);
            tc_stmt_print(s->then_s, indent + 2);
            break;
        case TC_S_BREAK:    printf("break\n"); break;
        case TC_S_CONTINUE: printf("continue\n"); break;
        case TC_S_FOR:
            printf("for\n");
            if (s->init)   { pad(indent + 2); printf("init:\n");   tc_stmt_print(s->init, indent + 4); }
            if (s->cond)   { pad(indent + 2); printf("cond:\n");   tc_expr_print(s->cond, indent + 4); }
            if (s->update) { pad(indent + 2); printf("update:\n"); tc_expr_print(s->update, indent + 4); }
            tc_stmt_print(s->then_s, indent + 2);
            break;
        case TC_S_FOREACH:
            printf("foreach ");
            if (s->var2) printf("%.*s, ", s->var2len, s->var2);
            printf("%.*s %s\n", s->var1len, s->var1, s->is_range ? "in-range" : "in");
            if (s->iter)      { pad(indent + 2); printf("%s:\n", s->is_range ? "start" : "coll"); tc_expr_print(s->iter, indent + 4); }
            if (s->iter_end)  { pad(indent + 2); printf("end:\n");  tc_expr_print(s->iter_end, indent + 4); }
            if (s->iter_step) { pad(indent + 2); printf("step:\n"); tc_expr_print(s->iter_step, indent + 4); }
            tc_stmt_print(s->then_s, indent + 2);
            break;
        case TC_S_DOWHILE:
            printf("do-while\n");
            tc_stmt_print(s->then_s, indent + 2);
            if (s->cond) { pad(indent + 2); printf("while:\n"); tc_expr_print(s->cond, indent + 4); }
            break;
        case TC_S_MATCH:
            printf("match-stmt\n");
            pad(indent + 2); printf("target:\n"); tc_expr_print(s->cond, indent + 4);
            for (int i = 0; i < s->nscases; i++) {
                pad(indent + 2); printf("arm:\n");
                pad(indent + 4); printf("pat:\n"); tc_expr_print(s->scases[i].pat, indent + 6);
                if (s->scases[i].guard)      { pad(indent + 4); printf("guard:\n"); tc_expr_print(s->scases[i].guard, indent + 6); }
                if (s->scases[i].body_expr)  { pad(indent + 4); printf("=>\n"); tc_expr_print(s->scases[i].body_expr, indent + 6); }
                else if (s->scases[i].body_block) tc_stmt_print(s->scases[i].body_block, indent + 4);
            }
            break;
        case TC_S_FNDECL: printf("fn-decl-stmt\n"); tc_decl_print(s->fndecl, indent + 2); break;
        case TC_S_SELECT: printf("select { … }\n"); break;
        default: printf("<err-stmt>\n"); break;
    }
}

static void print_generics(const tc_generic *g, int n) {
    if (!n) return;
    printf("<");
    for (int i = 0; i < n; i++) {
        if (i) printf(", ");
        printf("%.*s", g[i].namelen, g[i].name);
        if (g[i].constraint) { printf(": "); tc_type_print(g[i].constraint); }
    }
    printf(">");
}

void tc_decl_print(const tc_decl *d, int indent) {
    pad(indent);
    if (!d) { printf("<null-decl>\n"); return; }
    switch (d->kind) {
        case TC_D_FN:
            printf("%s%s %.*s", d->is_local ? "local " : "", d->is_cfn ? "cfn" : "fn",
                   d->namelen, d->name);
            print_generics(d->generics, d->ngenerics);
            printf("(");
            for (int i = 0; i < d->nparams; i++) {
                if (i) printf(", ");
                if (d->params[i].is_mut) printf("mut ");
                printf("%.*s", d->params[i].namelen, d->params[i].name);
                if (d->params[i].type) { printf(": "); tc_type_print(d->params[i].type); }
            }
            printf(")");
            if (d->ret) { printf(" -> "); tc_type_print(d->ret); }
            printf("\n");
            if (d->body_expr) { pad(indent + 2); printf("=\n"); tc_expr_print(d->body_expr, indent + 4); }
            else if (d->body_block) tc_stmt_print(d->body_block, indent + 2);
            break;
        case TC_D_TYPE:
            printf("type %.*s", d->namelen, d->name);
            print_generics(d->generics, d->ngenerics);
            printf(" = "); tc_type_print(d->aliased); printf("\n");
            break;
        case TC_D_LET:
            printf("let (global)\n");
            for (int i = 0; i < d->nvars; i++) print_vardecl(&d->vars[i], indent + 2);
            break;
        case TC_D_IMPORT:
            printf("import from %.*s%s\n", d->import_pathlen, d->import_path,
                   d->import_all ? " *" : "");
            break;
        case TC_D_NAMESPACE:
            printf("namespace %.*s\n", d->namelen, d->name);
            for (int i = 0; i < d->nsubdecls; i++) tc_decl_print(d->subdecls[i], indent + 2);
            break;
        case TC_D_EXTERN:    printf("extern %.*s { … }\n", d->namelen, d->name); break;
        case TC_D_PROTOTYPE: printf("prototype %.*s { … }\n", d->namelen, d->name); break;
        default: printf("<err-decl>\n"); break;
    }
}

void tc_module_print(const tc_module *m) {
    printf("module (%d decls)\n", m->ndecls);
    for (int i = 0; i < m->ndecls; i++) tc_decl_print(m->decls[i], 2);
}

const char *tc_decl_dotted_name(tc_arena *a, const tc_decl *ns, const char *name, int len, int *outlen) {
    int plen = 0;                                                    /* "Outer.Inner." */
    for (const tc_decl *q = ns; q; q = q->parent_ns) plen += (q->ir_name ? q->ir_namelen : q->namelen) + 1;
    char *nm = tc_arena_alloc(a, (size_t)(plen + len) + 1);
    int at = plen;
    for (const tc_decl *q = ns; q; q = q->parent_ns) {
        int ql = q->ir_name ? q->ir_namelen : q->namelen;
        at -= ql + 1; memcpy(nm + at, q->ir_name ? q->ir_name : q->name, (size_t)ql); nm[at + ql] = '.';
    }
    memcpy(nm + plen, name, (size_t)len); nm[plen + len] = 0;
    if (outlen) *outlen = plen + len;
    return nm;
}

tc_decl *tc_namespace_child(const tc_decl *ns, const char *name, int len, tc_vardecl **var) {
    if (var) *var = NULL;
    if (!ns) return NULL;
    for (int i = 0; i < ns->nsubdecls; i++) {
        tc_decl *sd = ns->subdecls[i];
        if (!sd) continue;
        if (sd->kind == TC_D_LET) {
            for (int j = 0; j < sd->nvars; j++)
                if (!sd->vars[j].dkind && sd->vars[j].name && sd->vars[j].namelen == len && memcmp(sd->vars[j].name, name, (size_t)len) == 0) {
                    if (var) *var = &sd->vars[j];
                    return sd;
                }
            continue;
        }
        if (!sd->name) continue;
        int bl; const char *bn = tc_decl_basename(sd, &bl);
        if (bl == len && memcmp(bn, name, (size_t)len) == 0) return sd;
    }
    return NULL;
}

const char *tc_decl_basename(const tc_decl *d, int *len) {
    if (!d || !d->name) { *len = 0; return NULL; }
    if (d->basenamelen > 0 && d->basenamelen <= d->namelen) { *len = d->basenamelen; return d->name + d->namelen - d->basenamelen; }
    *len = d->namelen; return d->name;
}
