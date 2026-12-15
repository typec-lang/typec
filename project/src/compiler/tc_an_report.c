#include <stdarg.h>

#include "tc_an_in.h"

static uint32_t text_hash(const char *s, int len) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

uint32_t an_intern(struct tc_an *an, const char *s, int len) {
    if ((an->nnames + 1) * 2 > an->namehcap) {
        uint32_t cap = an->namehcap ? an->namehcap * 2 : 1024;
        free(an->namehash);
        an->namehash = calloc(cap, sizeof *an->namehash);
        if (!an->namehash) abort();
        an->namehcap = cap;
        for (uint32_t i = 0; i < an->nnames; i++) {
            uint32_t at = text_hash(an->names[i].s, an->names[i].len) & (cap - 1);
            while (an->namehash[at]) at = (at + 1) & (cap - 1);
            an->namehash[at] = i + 1;
        }
    }
    uint32_t at = text_hash(s, len) & (an->namehcap - 1);
    for (; an->namehash[at]; at = (at + 1) & (an->namehcap - 1)) {
        const an_name *n = &an->names[an->namehash[at] - 1];
        if (n->len == len && !memcmp(n->s, s, (size_t)len)) return an->namehash[at] - 1;
    }
    if (an->nnames == an->namecap) an->names = an_grow(an->names, &an->namecap, an->nnames + 1, sizeof *an->names);
    an->names[an->nnames] = (an_name){ s, len };
    an->namehash[at] = ++an->nnames;
    return an->nnames - 1;
}

void an_say(an_walk *w, uint32_t line, uint32_t col, tc_rule rule, const char *fmt, ...) {
    struct tc_an *an = w->an;
    if (w->alias_check && rule == TC_RULE_MUTABILITY_CONST_WRITE) w->alias_error = 1;
    if (!w->report || !an->judged[w->body]) return;
    tc_an_diag d = { .path = w->b->src ? w->b->src : "", .line = line, .col = col, .rule = rule };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d.msg, sizeof d.msg, fmt, ap);
    va_end(ap);
    AN_PUSH(an->diags, d);
}

static int diag_cmp(const void *x, const void *y) {
    const tc_an_diag *a = x, *b = y;
    int c = strcmp(a->path, b->path);
    if (c) return c;
    if (a->line != b->line) return a->line < b->line ? -1 : 1;
    if (a->col != b->col) return a->col < b->col ? -1 : 1;
    if (a->rule != b->rule) return a->rule < b->rule ? -1 : 1;
    return strcmp(a->msg, b->msg);
}

void an_report_sort(struct tc_an *an) {
    uint32_t k = 0;
    if (an->diags.n) qsort(an->diags.at, an->diags.n, sizeof *an->diags.at, diag_cmp);
    for (uint32_t i = 0; i < an->diags.n; i++) {
        const tc_an_diag *d = &an->diags.at[i], *last = k ? &an->diags.at[k - 1] : NULL;
        if (last && last->line == d->line && last->col == d->col && last->rule == d->rule && !strcmp(last->path, d->path)) continue;
        an->diags.at[k++] = *d;
    }
    an->diags.n = k;
}

int tc_an_count(const tc_an *an) { return (int)an->diags.n; }

const tc_an_diag *tc_an_at(const tc_an *an, int i) { return &an->diags.at[i]; }

void tc_an_print(const tc_an *an, FILE *out) {
    for (uint32_t i = 0; i < an->diags.n; i++) {
        const tc_an_diag *d = &an->diags.at[i];
        fprintf(out, "%s:%u:%u: %s: %s\n", d->path, d->line, d->col, tc_rule_code(d->rule), d->msg);
    }
}

static void print_node(const tc_an *an, const tc_ops_body *b, const an_facts *f, uint32_t i, FILE *out) {
    const an_obj *n = an_fact_node(an, f, i);
    switch ((an_kind)n->kind) {
        case AN_K_UNKNOWN: fputs("unknown", out); break;
        case AN_K_INPUT: {
            const tc_ops_slot *s = &b->slots[n->a];
            if (s->name) fprintf(out, "%.*s", s->namelen, s->name); else fprintf(out, "%%%d", n->a);
            break;
        }
        case AN_K_PART:
            print_node(an, b, f, (uint32_t)n->a, out);
            if (n->b == AN_P_ELEMENT) fputs("[]", out);
            else if ((uint32_t)n->b >= AN_P_FIELD) fprintf(out, ".%.*s", an->names[n->b - AN_P_FIELD].len, an->names[n->b - AN_P_FIELD].s);
            else if (n->b >= AN_P_CAPTURE) fprintf(out, ".capture%d", n->b - AN_P_CAPTURE);
            else if (n->b == AN_P_RESULT) fputs(".result", out);
            else if (n->b == AN_P_OWNED) fputs(".owned", out);
            else fprintf(out, "#%d", n->b - AN_P_PAYLOAD);
            break;
        case AN_K_REST:
            print_node(an, b, f, (uint32_t)n->a, out);
            fputs(".**", out);
            if (n->b == AN_P_ELEMENT) fputs("[]", out);
            else if ((uint32_t)n->b >= AN_P_FIELD) fprintf(out, ".%.*s", an->names[n->b - AN_P_FIELD].len, an->names[n->b - AN_P_FIELD].s);
            break;
        case AN_K_GIVEN: fprintf(out, "given@%d.%d", n->a, n->idx); break;
        case AN_K_GLOBAL: fprintf(out, "global %.*s", an->p->globals[n->a].namelen, an->p->globals[n->a].name); break;
        case AN_K_MADE:
            fprintf(out, "made@%d", n->a);
            if (n->idx) fprintf(out, ".%d", n->idx);
            if ((n->flags & AN_F_FN) && n->fn >= 0) fprintf(out, "(fn %.*s)", an->p->bodies[n->fn].namelen, an->p->bodies[n->fn].name);
            if (n->flags & AN_F_CORO) fputs("(coroutine)", out);
            if (n->flags & AN_F_BLOB) fputs("(not known)", out);
            break;
    }
}

static void print_set(const tc_an *an, const tc_ops_body *b, const an_facts *f, an_set s, FILE *out) {
    for (uint32_t i = 0; i < s.n; i++) {
        an_ref r = an->frefs.at[s.at + i];
        fputs(i ? ", " : "", out);
        print_node(an, b, f, an_obj_of(r), out);
        if (r & AN_CONST) fputs(" const", out);
        if (r & AN_LOOSE) fputs(" (from storage)", out);
    }
}

void an_print_facts(const tc_an *an, const char *skip_prefix, FILE *out) {
    size_t skip = skip_prefix ? strlen(skip_prefix) : 0;
    for (int i = 0; i < an->p->nbodies; i++) {
        const tc_ops_body *b = &an->p->bodies[i];
        const an_facts *f = &an->facts[i];
        if (skip && b->path && !strncmp(b->path, skip_prefix, skip)) continue;
        fprintf(out, "%.*s%s%s%s\n", b->namelen, b->name, f->flags & AN_FACT_UNKNOWN ? " runs-unknown" : "", f->flags & AN_FACT_STRICT ? " strict" : "",
                an->judged[i] ? "" : " not-judged");
        if (f->writes.n) { fputs("  writes ", out); print_set(an, b, f, f->writes, out); fputc('\n', out); }
        for (uint32_t k = 0; k < f->nedges; k++) {
            const an_edge *e = &an->fedges.at[f->edges + k];
            fputs("  keeps ", out); print_set(an, b, f, e->to, out); fputs(" in ", out); print_node(an, b, f, e->obj, out);
            if (e->part == AN_P_ELEMENT) fputs(" []", out);
            else if (e->part >= AN_P_FIELD) fprintf(out, " .%.*s", an->names[e->part - AN_P_FIELD].len, an->names[e->part - AN_P_FIELD].s);
            else if (e->part >= AN_P_CAPTURE) fprintf(out, " capture %u", e->part - AN_P_CAPTURE);
            else if (e->part == AN_P_HELD) fputs(" (may hold)", out);
            else fprintf(out, " part %u", e->part);
            fputs(e->flags & AN_E_OPEN ? "\n" : " const\n", out);
        }
        for (uint32_t k = 0; k < f->nresults; k++) {
            fprintf(out, "  returns %u: ", k); print_set(an, b, f, an->fsets.at[f->results + k], out); fputc('\n', out);
        }
        for (uint32_t k = 0; k < f->nruns; k++) {
            const an_run *r = &an->fruns.at[f->runs + k];
            fputs(r->owner ? "  runs in the owner " : "  runs ", out); print_set(an, b, f, r->fn, out);
            for (uint32_t a = 0; a < r->nargs; a++) { fprintf(out, " | arg %u: ", a); print_set(an, b, f, an->fsets.at[r->args + a], out); }
            fputs(r->several ? " (more than once)\n" : "\n", out);
        }
        for (uint32_t k = 0; k < f->nneeds; k++) {
            const an_need *n = &an->fneeds.at[f->needs + k];
            static const char *const kinds[] = {
                [AN_NEED_CALLED] = "  needs what is written by ",
                [AN_NEED_INDIRECT] = "  checks the write of ",
                [AN_NEED_INDIRECT_RUN] = "  checks the run of ",
                [AN_NEED_SHARED_WRITE] = "  needs while shared the write of ",
                [AN_NEED_SHARED_RUN] = "  needs while shared the run of "
            };
            fputs(kinds[n->kind], out); print_node(an, b, f, n->w, out);
            fputs(n->kind >= AN_NEED_SHARED_WRITE ? " apart from what is shared: " : " apart from ", out); print_node(an, b, f, n->p, out); fputc('\n', out);
        }
        if (f->swrites.n) { fputs("  writes for sharing ", out); print_set(an, b, f, f->swrites, out); fputc('\n', out); }
        if (f->owrites.n) { fputs("  writes in an owner ", out); print_set(an, b, f, f->owrites, out); fputc('\n', out); }
        if (f->okeeps.n) { fputs("  keeps in an owner ", out); print_set(an, b, f, f->okeeps, out); fputc('\n', out); }
        for (uint32_t k = 0; k < f->nlefts; k++) {
            const an_left *l = &an->flefts.at[f->lefts + k];
            fputs("  leaves shared ", out); print_set(an, b, f, l->roots, out);
            fprintf(out, " (line %u%s)\n", l->line, l->flags & AN_SH_SURE ? ", on every exit" : "");
        }
        if (f->gives.n) { fputs("  gives to a process ", out); print_set(an, b, f, f->gives, out); fputc('\n', out); }
        if (f->flags & AN_FACT_GIVES) fputs("  gives to a process\n", out);
    }
}
