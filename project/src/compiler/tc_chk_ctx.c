/**
 * tc_chk_ctx.c - The substrate every other module calls down into and that calls nothing back: the diagnostic sink
 * (and the lock that keeps it safe while codegen checks from worker threads), the recorded types and
 * displays behind `@Type`, the per-thread recursion scratch, the current-file / home-scope discipline,
 * and the one-line predicates shared by everyone.
 */
#include "tc_chk.h"

/* Per-thread recursion scratch (was in tc_check — see the note in tc_check.h).
 * Parallel codegen calls tc_type_of() from several worker threads through ONE shared
 * tc_check, so these must be per-thread or they race. They are pure
 * recursion guards: each thread's walk has its own stack, which is the correct semantics. */
TC_TLS const tc_expr *tl_inprog[128];
TC_TLS int  tl_ninprog;
TC_TLS tc_decl *tl_inferstack[64];
TC_TLS int  tl_ninfer;
TC_TLS int  tl_provisional;
static TC_TLS tc_expr **tl_prov;
static TC_TLS int tl_prov_cap;
TC_TLS int  tl_nprov;
TC_TLS const void *tl_body_unit;

void prov_stamped(tc_expr *e) {
    if (tl_nprov == tl_prov_cap) {
        int nc = tl_prov_cap ? tl_prov_cap * 2 : 64;
        tc_expr **g = realloc(tl_prov, sizeof *g * (size_t)nc);
        if (!g) abort();
        tl_prov = g; tl_prov_cap = nc;
    }
    tl_prov[tl_nprov++] = e;
}

void prov_unstamp(int mark) {
    for (int i = mark; i < tl_nprov; i++) tl_prov[i]->sem = NULL;
    if (mark < tl_nprov) tl_nprov = mark;
    if (!tl_nprov && tl_prov) { free(tl_prov); tl_prov = NULL; tl_prov_cap = 0; }
}
/* Parallel CODEGEN calls tc_type_of() through ONE shared tc_check, and a lazily-typed node
 * can emit a diagnostic — so the diag buffer is appended from several worker threads at once
 * (TSan-confirmed — the second of the two races). The parallel CHECK phase is unaffected
 * (each job owns a tc_check clone with its own buffer), and codegen-time diagnostics are rare,
 * so a single lock costs nothing measurable. */
static tc_static_mutex diag_lock = TC_STATIC_MUTEX_INIT;   /* statically initialised: the first diagnostic can come from two threads at once */

/* A trial check (spec 3.9 step 3: a lambda argument is checked in each candidate's parameter context):
 * what the body being checked stamps and reports during it is listed, and tc_trial_end takes it back,
 * so the expression is checked again afterwards as if for the first time. Another body whose result is
 * inferred meanwhile is checked for good. */
TC_TLS int tl_trial;
static TC_TLS const void *tl_trial_unit;
static TC_TLS tc_expr **tl_trial_e; static TC_TLS int tl_ntrial_e, tl_trial_ecap;
static TC_TLS tc_decl **tl_trial_d; static TC_TLS int tl_ntrial_d, tl_trial_dcap;

void tc_trial_stamped(tc_expr *e) {
    if (tl_body_unit != tl_trial_unit) return;
    if (tl_ntrial_e == tl_trial_ecap) {
        int nc = tl_trial_ecap ? tl_trial_ecap * 2 : 64;
        tc_expr **g = realloc(tl_trial_e, sizeof *g * (size_t)nc);
        if (!g) abort();
        tl_trial_e = g; tl_trial_ecap = nc;
    }
    tl_trial_e[tl_ntrial_e++] = e;
}

void tc_trial_declared(tc_decl *d) {
    if (!tl_trial || tl_body_unit != tl_trial_unit) return;
    if (tl_ntrial_d == tl_trial_dcap) {
        int nc = tl_trial_dcap ? tl_trial_dcap * 2 : 8;
        tc_decl **g = realloc(tl_trial_d, sizeof *g * (size_t)nc);
        if (!g) abort();
        tl_trial_d = g; tl_trial_dcap = nc;
    }
    tl_trial_d[tl_ntrial_d++] = d;
}

void tc_trial_begin(tc_check *cc, tc_trial *t) {
    t->exprs = tl_ntrial_e; t->decls = tl_ntrial_d; t->diags = cc->ndiags; t->trecs = cc->ntrecs;
    t->unit = tl_trial_unit; t->last_diag = cc->last_diag;
    tl_trial_unit = tl_body_unit;
    tl_trial++;
}

/* The arguments a rest call regrouped (rest_rewrite_call), in the order they were written. */
static void trial_rest_undo(tc_check *cc, tc_expr *e) {
    if (e->rest_done && e->rest_k > 0 && e->nlist >= e->rest_p + e->rest_k) {
        int P = e->rest_p, K = e->rest_k, S = e->nlist - P - K, G = e->list[P]->nlist, N = P + G * K + S;
        tc_expr **list = tc_arena_alloc(cc->scratch, sizeof(tc_expr *) * (size_t)(N > 0 ? N : 1));
        for (int i = 0; i < P; i++) list[i] = e->list[i];
        for (int g = 0; g < G; g++) for (int j = 0; j < K; j++) list[P + g * K + j] = e->list[P + j]->list[g];
        for (int i = 0; i < S; i++) list[P + G * K + i] = e->list[P + K + i];
        e->list = list; e->nlist = N;
    }
    e->rest_done = 0; e->rest_p = 0; e->rest_k = 0;
}

/* Ends the trial `t` began. Returns the number of errors the checked body reported during it; the
 * first of them is put in `why` (`n` bytes), when given. */
int tc_trial_end(tc_check *cc, tc_trial *t, char *why, size_t n) {
    if (why && n) why[0] = 0;
    for (int i = t->exprs; i < tl_ntrial_e; i++) {
        tc_expr *e = tl_trial_e[i];
        e->sem = NULL; e->rmethod = NULL; e->rstore = NULL; e->rdecl = NULL; e->rfn = NULL; e->rvar = NULL; e->rextern = NULL;
        e->rfns = NULL; e->nrfns = 0; e->enum_case = NULL; e->coro_src = NULL; e->targs = NULL; e->ntargs = 0;
        e->guard_index = 0; e->guard_claim = NULL; e->nctor = NULL; e->nctorlen = 0; e->fn_want = NULL;
        e->empty_lit = NULL; e->lit_ok = 0; e->exhaustive = 0;
        if (e->kind == TC_E_CALL || e->kind == TC_E_INDEX) trial_rest_undo(cc, e);
    }
    tl_ntrial_e = t->exprs;
    for (int i = t->decls; i < tl_ntrial_d; i++) {
        tl_trial_d[i]->sem_ret = NULL; tl_trial_d[i]->ret_empty = NULL; tl_trial_d[i]->ret_recursive = 0;
    }
    tl_ntrial_d = t->decls;
    int errors = 0, kept = t->diags;
    tc_static_mutex_lock(&diag_lock);
    for (int i = t->diags; i < cc->ndiags; i++) {
        tc_diag *d = &cc->diags[i];
        if (d->unit != tl_trial_unit) { cc->diags[kept++] = *d; continue; }
        if (d->warn) cc->warnings--;
        else {
            if (!errors && why && n) snprintf(why, n, "%u:%u: %s", d->line, d->col, d->msg);
            cc->errors--; errors++;
        }
        free((char *)d->detail);
    }
    cc->ndiags = kept; cc->last_diag = NULL;
    tc_static_mutex_unlock(&diag_lock);
    kept = t->trecs;
    for (int i = t->trecs; i < cc->ntrecs; i++)
        if (cc->trecs[i].unit != tl_trial_unit) cc->trecs[kept++] = cc->trecs[i];
    cc->ntrecs = kept;
    tl_trial--;
    tl_trial_unit = t->unit;
    if (!tl_trial) {
        free(tl_trial_e); tl_trial_e = NULL; tl_trial_ecap = 0;
        free(tl_trial_d); tl_trial_d = NULL; tl_trial_dcap = 0;
    }
    return errors;
}

/* forward declarations (module-local) */
static tc_scope *scope_for_namespace(tc_check *cc, tc_scope *g, tc_decl *ns);

tc_typerec *record_type(tc_check *cc, const char *name, int len, uint32_t line, tc_sem *t) {
    if (!name) return NULL;
    if (cc->ntrecs == cc->trec_cap) {
        cc->trec_cap = cc->trec_cap ? cc->trec_cap * 2 : 32;
        cc->trecs = realloc(cc->trecs, sizeof(tc_typerec) * cc->trec_cap);
    }
    tc_typerec *rr = &cc->trecs[cc->ntrecs++];
    rr->name = name; rr->namelen = len; rr->line = line; rr->type = t; rr->display = NULL; rr->unit = tl_body_unit;
    return rr;
}

/* Record a variable *use*'s type: update an existing (line, name) so the last (most-narrowed)
 * use on a line wins — e.g. `if x != null => x.value` records `x` as Box, not Box?. */
tc_typerec *record_use_type(tc_check *cc, const char *name, int len, uint32_t line, tc_sem *t) {
    if (!name) return NULL;
    for (int i = cc->trec_base; i < cc->ntrecs; i++)
        if (cc->trecs[i].line == line && cc->trecs[i].namelen == len &&
            memcmp(cc->trecs[i].name, name, (size_t)len) == 0) { cc->trecs[i].type = t; return &cc->trecs[i]; }
    return record_type(cc, name, len, line, t);
}

/* A match-coverage bitmap sized to the actual case count.
 *
 * These were `int covered[64]` with every loop guarded by `c < 64`, so no memory was
 * corrupted — but a variant or enum with more than 64 cases had its tail silently treated
 * as COVERED, and a non-exhaustive match over it was accepted. Enums with more than 64
 * cases are entirely realistic (error codes, opcodes), so this grows instead. */
char *cov_alloc(tc_check *cc, int n) {
    size_t sz = (size_t)(n > 0 ? n : 1);
    char *p = tc_arena_alloc(cc->scratch, sz);
    memset(p, 0, sz);
    return p;
}

tc_sem *P(tc_check *cc, tc_sem_kind k) { return tc_sem_prim(cc->sem, k); }

/* Per-import visibility: a top-level name DEFINED in another file must be imported
 * (by name or alias) by the file using it. The merged namespace still resolves the
 * sym — this is only the diagnostic. Lenient when attribution is unknown. */
/* May a `let const` attribute be written through receiver `recv` here? Only the constructor writing
 * the object under construction: inside `init`, receiver `this` (`this.c = v`, `this.{c: v}` — the
 * latter is a copy, but its field-level rule is the same). ONE rule for `=` and `.{}`. */
int const_attr_write_allowed(tc_check *cc, const tc_expr *recv) {
    return cc->in_init && !cc->lambda_depth && recv && recv->kind == TC_E_THIS;
}

/* Same source file? src_path is the loader's interned path (one pointer per module), so pointer
 * equality IS the rule — NULL (harness / single-file entry points) only equals NULL. */
int same_file(const char *a, const char *b) { return a == b; }

int name_visible(tc_check *cc, tc_sym *s) {
    const char *use = tc_scope_cur_src();                  /* the file being checked (tc_resolve's thread-local) */
    if (!s || !s->decl || !s->decl->src_path || !cc->module || !use) return 1;
    const char *def = s->decl->src_path;
    if (same_file(use, def)) return 1;
    if (tc_sym_is_local(s)) return 0;                  /* `local` never leaves its file  */
    for (int i = 0; i < cc->module->ndecls; i++) {
        tc_decl *d = cc->module->decls[i];
        if (!d || d->kind != TC_D_IMPORT || d->src_path != use) continue;
        if (d->import_implicit) {                      /* the parser's import: only what `shared` and `when` name */
            if (d->import_src == def && s->decl->std_mark) return 1;
            continue;
        }
        if (d->import_all) {                           /* `import *` opens the module it names */
            if (d->import_src != def) continue;
            atomic_store_explicit(&d->import_all_used, 1, memory_order_relaxed);
            return 1;
        }
        for (int k = 0; k < d->nimports; k++) {
            const char *bn = d->imports[k].alias ? d->imports[k].alias : d->imports[k].name;
            int bnl = d->imports[k].alias ? d->imports[k].aliaslen : d->imports[k].namelen;
            if (bnl == s->namelen && memcmp(bn, s->name, (size_t)bnl) == 0) {
                atomic_store_explicit(&d->imports[k].used, 1, memory_order_relaxed);
                return 1;
            }
        }
    }
    return 0;
}

void tc_check_diag_lock_init(void) { /* kept for its callers; the lock needs no init call now (tc_static_mutex) */ }

static void vdiag(tc_check *cc, uint32_t line, uint32_t col, tc_rule rule, int general, const char *fmt, va_list ap) {
    if (cc->mismatch_muted && rule == TC_RULE_TYPE_MISMATCH) return;
    char msg[256];   /* must match tc_diag::msg — was 120, silently truncating any actionable
                      * (remedy-bearing) diagnostic mid-sentence */
    vsnprintf(msg, sizeof msg, fmt, ap);
    const tc_decl *cd = (const tc_decl *)cc->cur_decl;
    const char *path = (cd && cd->src_path) ? cd->src_path : (tc_scope_cur_src() ? tc_scope_cur_src() : cc->path);
    tc_static_mutex_lock(&diag_lock);
    for (int i = 0; i < cc->ndiags; i++)             /* dedupe (bodies are walked twice: infer + check) —
                                                      * message included so distinct findings on one line survive */
        if (cc->diags[i].line == line && cc->diags[i].col == col &&
            (cc->diags[i].path == path || (cc->diags[i].path && path && strcmp(cc->diags[i].path, path) == 0)) &&
            cc->diags[i].rule == rule && (general || cc->diags[i].general || strcmp(cc->diags[i].msg, msg) == 0)) {
            if (!general && cc->diags[i].general) {      /* the cause replaces the general message */
                snprintf(cc->diags[i].msg, sizeof cc->diags[i].msg, "%s", msg);
                cc->diags[i].general = 0;
            }
            cc->last_diag = &cc->diags[i];
            tc_static_mutex_unlock(&diag_lock);
            return;
        }
    if (cc->ndiags == cc->diag_cap) {
        cc->diag_cap = cc->diag_cap ? cc->diag_cap * 2 : 32;
        cc->diags = realloc(cc->diags, sizeof(tc_diag) * cc->diag_cap);
    }
    tc_diag *d = &cc->diags[cc->ndiags++];
    d->line = line; d->col = col; d->rule = rule; d->warn = tc_rule_is_warning(rule); d->detail = NULL; d->general = (char)general;
    d->code = tc_rule_code(rule);
    d->path = path;
    d->unit = tl_body_unit;
    snprintf(d->msg, sizeof d->msg, "%s", msg);
    cc->last_diag = d;                       /* so diag_explain can attach to it */
    if (d->warn) cc->warnings++; else cc->errors++;
    tc_static_mutex_unlock(&diag_lock);
}

void diag_at(tc_check *cc, uint32_t line, uint32_t col, tc_rule rule, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vdiag(cc, line, col, rule, 0, fmt, ap); va_end(ap);
}

void diag_general(tc_check *cc, uint32_t line, uint32_t col, tc_rule rule, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vdiag(cc, line, col, rule, 1, fmt, ap); va_end(ap);
}

/* Attach a nested explanation to the diagnostic just emitted. Called only where the
 * checker already has both sides of a failed relation, so the chain costs nothing on
 * programs that type-check. */
void diag_explain(tc_check *cc, tc_sem *from, tc_sem *to) {
    if (!cc->last_diag || !from || !to || cc->last_diag->detail) return;
    char buf[1024];
    if (tc_sem_explain(cc->sem, from, to, buf, sizeof buf) == 0) return;
    size_t n = strlen(buf);
    char *d = (char *)malloc(n + 1);
    if (!d) return;
    memcpy(d, buf, n + 1);
    cc->last_diag->detail = d;
}

void diag(tc_check *cc, const tc_expr *e, tc_rule rule, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vdiag(cc, e->line, e->col, rule, 0, fmt, ap); va_end(ap);
}

/* Attach `text` to the diagnostic just emitted for `rule` at `e`. */
void diag_note(tc_check *cc, const tc_expr *e, tc_rule rule, const char *text) {
    tc_diag *d = cc->last_diag;
    if (!d || d->detail || d->rule != rule || d->line != e->line || d->col != e->col || !text || !text[0]) return;
    size_t n = strlen(text);
    char *copy = (char *)malloc(n + 1);
    if (!copy) return;
    memcpy(copy, text, n + 1);
    d->detail = copy;
}

/* a primitive type name used as a conversion constructor: `string(x)`, `uint(x)`, … */
int prim_ctor_kind(const char *n, int len, tc_sem_kind *out) {
#define K(s, k) if (len == (int)(sizeof(s) - 1) && memcmp(n, s, (size_t)len) == 0) { *out = k; return 1; }
    K("string", TCS_STRING) K("uint", TCS_UINT) K("int", TCS_INT) K("byte", TCS_BYTE)
    K("f32", TCS_F32) K("f64", TCS_F64) K("bool", TCS_BOOL)
#undef K
    return 0;
}

int is_num(tc_sem_kind k) { return k == TCS_INT || k == TCS_UINT || k == TCS_BYTE || k == TCS_F32 || k == TCS_F64; }

int is_int(tc_sem_kind k) { return k == TCS_INT || k == TCS_UINT || k == TCS_BYTE; }

int unknown_operand(tc_sem_kind k) { return k == TCS_ANY || k == TCS_NAMED || k == TCS_NOMINAL || k == TCS_ERROR; }

/* Make decl `d`'s file THE current file of name resolution (tc_resolve's thread-local) for the
 * duration of a unit of work: the module pass walks every file's declarations, and each one's names
 * must resolve as that file sees them (std's `Comparable<T>` beside a user's `Comparable`). Always
 * paired with leave_decl_src(prev). */
const char *enter_decl_src(tc_check *cc, const tc_decl *d) {
    const char *prev = tc_scope_cur_src();
    tc_scope_prefer_src(d ? d->src_path : NULL, cc->module);
    return prev;
}

void leave_decl_src(tc_check *cc, const char *prev) { tc_scope_prefer_src(prev, cc->module); }

tc_scope *decl_home_scope(tc_check *cc, tc_decl *d) {
    tc_scope *g = cc->global_scope ? cc->global_scope : cc->scope;
    return (d && d->parent_ns) ? scope_for_namespace(cc, g, d->parent_ns) : g;
}

/* THE rule for lowering one of declaration `d`'s own type annotations (a member, attribute,
 * parameter or super of a class / interface / impl / struct): in `d`'s home scope and as `d`'s FILE
 * sees names — not the consumer's scope or file. A class in file A whose attribute is A's `local`
 * Packet must keep meaning A's Packet when B (with its own Packet) reads it. */
tc_sem *lower_decl_type(tc_check *cc, tc_decl *d, tc_type *t) {
    if (!t) return P(cc, TCS_ANY);
    const char *psrc = enter_decl_src(cc, d);
    tc_sem *r = tc_lower_type_scoped(cc->sem, decl_home_scope(cc, d), t);
    leave_decl_src(cc, psrc);
    return r;
}

int name_eq(const char *a, int al, const char *b, int bl) {
    return al == bl && memcmp(a, b, (size_t)al) == 0;
}

/* Find a top-level function declaration by name (for type-guard narrowing). */
tc_decl *chk_find_fn_decl(tc_check *cc, const char *nm, int nl) {
    if (!cc->module) return NULL;
    for (int i = 0; i < cc->module->ndecls; i++) {
        tc_decl *d = cc->module->decls[i];
        if (d && d->kind == TC_D_FN && d->name && d->namelen == nl && memcmp(d->name, nm, (size_t)nl) == 0) return d;
    }
    return NULL;
}

static int clipped(int pos, int wrote, int cap) { return wrote < 0 ? pos : pos + wrote < cap ? pos + wrote : cap - 1; }

/* Build the display for `coro f` — `coro(p: T, …) -> R` with the coroutine function's parameter
 * names, which sem types don't carry. Returns an arena string, or NULL if `f` isn't a named fn / lambda. */
const char *build_coroutine_display(tc_check *cc, tc_expr *init) {
    if (!init || init->kind != TC_E_COROUTINE || !init->a) return NULL;
    tc_expr *f = init->a;
    tc_param *params = NULL; int nparams = 0; tc_type *ret = NULL;
    if (f->kind == TC_E_IDENT) {
        tc_decl *fd = chk_find_fn_decl(cc, f->name, f->namelen);
        if (!fd) return NULL;
        params = fd->params; nparams = fd->nparams; ret = fd->ret;
    } else if (f->kind == TC_E_LAMBDA) {
        params = f->params; nparams = f->nparams; ret = f->type;
    } else return NULL;
    char buf[256]; int pos = clipped(0, snprintf(buf, sizeof buf, "coro("), (int)sizeof buf);
    for (int i = 0; i < nparams && pos < (int)sizeof buf - 1; i++) {
        char tb[80];
        tc_sem *pt = params[i].type ? tc_lower_type_scoped(cc->sem, cc->scope, params[i].type) : tc_sem_prim(cc->sem, TCS_ANY);
        tc_sem_to_string(pt, tb, sizeof tb);
        pos = clipped(pos, snprintf(buf + pos, sizeof buf - (size_t)pos, "%s%.*s: %s", i ? ", " : "", params[i].namelen, params[i].name ? params[i].name : "", tb),
                      (int)sizeof buf);
    }
    char rb[80];
    tc_sem *rt = ret ? tc_lower_type_scoped(cc->sem, cc->scope, ret) : tc_sem_prim(cc->sem, TCS_VOID);
    tc_sem_to_string(rt, rb, sizeof rb);
    if (pos < (int)sizeof buf - 1) pos = clipped(pos, snprintf(buf + pos, sizeof buf - (size_t)pos, ") -> %s", rb), (int)sizeof buf);
    return tc_arena_strndup(cc->scratch, buf, (size_t)pos);
}

int sem_is_builtin_decl(const void *d) {
    return d == &tc_b_channel || d == &tc_b_sender || d == &tc_b_receiver ||
           d == &tc_b_process || d == &tc_b_coroutine ||
           d == &tc_b_chanstatus || d == &tc_b_procstatus;
}

/* `shared<T>`: the handle class the resolved standard library module declares, never a class of that name. */
int sem_std_shared(const tc_sem *t) {
    const tc_decl *d = t && t->kind == TCS_NOMINAL ? (const tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->std_mark == TC_STD_SHARED && t->nmembers == 1;
}

/* A channel or a sender: the receiver of the built-in `send` and `trySend`. */
int sem_send_end(const tc_sem *t) {
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    return t && t->kind == TCS_NOMINAL && (t->decl == &tc_b_channel || t->decl == &tc_b_sender);
}

/* the module-level `let` variable a global symbol (or its import alias) names — NULL for anything else */
tc_vardecl *global_var_of(tc_sym *s) { return (s && s->kind == TC_SYM_VAR) ? s->var : NULL; }

/* Format `fn(name: T, …) -> RET` from a decl + its signature, with param names
 * (which aren't part of type identity, so they live only in this display form).
 * Type-guard returns render as `param is T`. */
const char *format_fn_display(tc_check *cc, tc_decl *d, tc_sem *sig) {
    char buf[256]; size_t pos = 0; int n;
    const char *prev = enter_decl_src(cc, d);
    n = snprintf(buf, sizeof buf, "%s", d->is_cfn ? "cfn" : "fn"); if (n > 0) pos += (size_t)n;
    if (d->ngenerics > 0 && pos < sizeof buf) {           /* `fn<T, E>(…)` — generic parameter list */
        n = snprintf(buf + pos, sizeof buf - pos, "<"); if (n > 0) pos += (size_t)n;
        for (int i = 0; i < d->ngenerics && pos < sizeof buf; i++) {
            n = snprintf(buf + pos, sizeof buf - pos, "%s%.*s", i ? ", " : "", d->generics[i].namelen, d->generics[i].name);
            if (n > 0) pos += (size_t)n;
            if (d->generics[i].constraint && pos < sizeof buf) {   /* `<T: Serializable>` */
                char cb[96]; tc_sem_to_string(tc_lower_type_scoped(cc->sem, cc->scope, d->generics[i].constraint), cb, sizeof cb);
                n = snprintf(buf + pos, sizeof buf - pos, ": %s", cb); if (n > 0) pos += (size_t)n;
            }
        }
        if (pos < sizeof buf) { n = snprintf(buf + pos, sizeof buf - pos, ">"); if (n > 0) pos += (size_t)n; }
    }
    if (pos < sizeof buf) { n = snprintf(buf + pos, sizeof buf - pos, "("); if (n > 0) pos += (size_t)n; }
    for (int i = 0; i < d->nparams && i < sig->nmembers && pos < sizeof buf; i++) {
        char tb[96]; tc_sem_to_string(sig->members[i], tb, sizeof tb);
        n = snprintf(buf + pos, sizeof buf - pos, "%s%.*s: %s", i ? ", " : "",
                     d->params[i].namelen, d->params[i].name, tb);
        if (n > 0) pos += (size_t)n;
    }
    if (pos < sizeof buf) {
        if (d->ret && d->ret->kind == TC_T_GUARD) {
            char gb[96]; tc_sem_to_string(tc_lower_type_scoped(cc->sem, cc->scope, d->ret->of), gb, sizeof gb);
            char cb[96]; cb[0] = '\0';                /* the guarded generic's constraint, if any (`x is T: Serializable`) */
            if (d->ret->of && d->ret->of->kind == TC_T_NAME)
                for (int g = 0; g < d->ngenerics; g++)
                    if (d->generics[g].constraint && name_eq(d->generics[g].name, d->generics[g].namelen, d->ret->of->name, d->ret->of->namelen))
                        { tc_sem_to_string(tc_lower_type_scoped(cc->sem, cc->scope, d->generics[g].constraint), cb, sizeof cb); break; }
            if (cb[0]) snprintf(buf + pos, sizeof buf - pos, ") -> %.*s is %s: %s", d->ret->namelen, d->ret->name, gb, cb);
            else snprintf(buf + pos, sizeof buf - pos, ") -> %.*s is %s", d->ret->namelen, d->ret->name, gb);
        } else {
            char rb[96]; tc_sem_to_string(sig->elem, rb, sizeof rb);
            snprintf(buf + pos, sizeof buf - pos, ") -> %s", rb);
        }
    }
    leave_decl_src(cc, prev);
    return tc_arena_strndup(cc->scratch, buf, strlen(buf));
}

/* Display a variant-constructor result as `Variant.Ctor<args>` (the reference's form),
 * not the bare variant `Variant<args>`. Returns an arena string, or NULL if `init` isn't
 * a `Variant.Ctor(...)` call yielding a variant nominal. */
/* Display for a generic fn instantiated without a call (`isType<{x: uint}>`): reconstruct
 * `fn(name: T', …) -> R'` (or `… -> x is T'`) from the decl with its type args substituted. */
const char *generic_fn_inst_display(tc_check *cc, tc_expr *init) {
    if (!init || init->kind != TC_E_IDENT || init->ntlist <= 0 || !cc->scope) return NULL;
    tc_sym *s = tc_scope_lookup(cc->scope, init->name, init->namelen);
    if (!s || s->kind != TC_SYM_FN) return NULL;
    tc_decl *d = s->decl ? s->decl : (s->noverloads > 0 ? s->overloads[0] : NULL);
    if (!d || d->ngenerics == 0) return NULL;
    tc_gbind binds[16]; int nb = d->ngenerics > 16 ? 16 : d->ngenerics;
    for (int g = 0; g < nb; g++) { binds[g].name = d->generics[g].name; binds[g].len = d->generics[g].namelen;
                                   binds[g].type = (g < init->ntlist) ? tc_lower_type_scoped(cc->sem, cc->scope, init->tlist[g]) : NULL; }
    char *buf = tc_arena_alloc(cc->scratch, 256);
    int pos = snprintf(buf, 256, "%s(", d->is_cfn ? "cfn" : "fn");
    for (int i = 0; i < d->nparams && pos < 256; i++) {
        tc_sem *pt = d->params[i].type ? tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, cc->scope, d->params[i].type), binds, nb) : P(cc, TCS_ANY);
        char tb[96]; tc_sem_to_string(pt, tb, sizeof tb);
        pos += snprintf(buf + pos, 256 - pos, "%s%.*s: %s", i ? ", " : "", d->params[i].namelen, d->params[i].name ? d->params[i].name : "_", tb);
    }
    if (pos < 256) pos += snprintf(buf + pos, 256 - pos, ")");
    if (pos < 256) {
        if (d->ret && d->ret->kind == TC_T_GUARD) {       /* `-> x is T'` (the guarded type is a nested position → bare struct) */
            tc_sem *gt = tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, cc->scope, d->ret->of), binds, nb);
            char gb[96]; tc_sem_to_string(gt, gb, sizeof gb);
            const char *g2 = strncmp(gb, "struct ", 7) == 0 ? gb + 7 : gb;
            snprintf(buf + pos, 256 - pos, " -> %.*s is %s", d->ret->namelen, d->ret->name, g2);
        } else {
            tc_sem *rt = d->ret ? tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, cc->scope, d->ret), binds, nb) : P(cc, TCS_VOID);
            char rb[96]; tc_sem_to_string(rt, rb, sizeof rb);
            snprintf(buf + pos, 256 - pos, " -> %s", rb);
        }
    }
    return buf;
}

/* The scope a namespace body checks against: subdecls (shadowing the module) over `g`.
 * Mirrors tc_resolve_module's symbol kinds so all downstream checker machinery
 * (ident typing, const rules, call resolution) behaves exactly as at module level. */
tc_scope *ns_member_scope(tc_check *cc, tc_scope *g, tc_decl *nsd) {
    tc_scope *s = tc_scope_new(cc->scratch, g);
    for (int i = 0; i < nsd->nsubdecls; i++) {
        tc_decl *sd = nsd->subdecls[i];
        if (!sd) continue;
        if (sd->kind == TC_D_LET) {
            for (int j = 0; j < sd->nvars; j++) {
                tc_vardecl *v = &sd->vars[j];
                if (!v->name || v->dkind) continue;
                tc_sym *y = tc_scope_add(s, TC_SYM_VAR, v->name, v->namelen, sd);
                if (y) y->var = v;
            }
            continue;
        }
        if (!sd->name) continue;
        switch (sd->kind) {
            case TC_D_TYPE: { int bl; const char *bn = tc_decl_basename(sd, &bl); tc_scope_add(s, TC_SYM_TYPE, bn, bl, sd); break; }
            case TC_D_FN:        tc_scope_add(s, TC_SYM_FN, sd->name, sd->namelen, sd); break;
            case TC_D_NAMESPACE:
            case TC_D_EXTERN:    tc_scope_add(s, TC_SYM_NAMESPACE, sd->name, sd->namelen, sd); break;
            default: break;
        }
    }
    s->namespace_decl = nsd;
    const char *nsrc = enter_decl_src(cc, nsd);
    for (int i = 0; i < s->nsyms; i++)
        if (s->syms[i].kind == TC_SYM_VAR && s->syms[i].var && s->syms[i].var->type)
            s->syms[i].type = global_type(cc, s->syms[i].var, tc_lower_type_scoped(cc->sem, s, s->syms[i].var->type));
    leave_decl_src(cc, nsrc);
    {   /* type the const initializers UNDER the ns scope: they read sibling and enclosing members.
         * The first build checks a declared type; later builds read the initializer's memo. */
        tc_scope *saved = cc->scope; cc->scope = s;
        const void *sav_unit = tl_body_unit; tl_body_unit = NULL;
        for (int i = 0; i < s->nsyms; i++) {
            tc_sym *y = &s->syms[i];
            tc_vardecl *v = y->kind == TC_SYM_VAR ? y->var : NULL;
            if (!v || !v->init) continue;
            if (!y->type) { bind_global_var(cc, s, y, v); continue; }
            if (v->init->sem) continue;
            const char *psrc = enter_decl_src(cc, y->decl);
            fn_value_context(cc, v->init, (tc_sem *)y->type);
            tc_sem *it = type_of(cc, v->init);
            if (!assignable_ctx(cc, v->init, it, (tc_sem *)y->type)) {
                diag(cc, v->init, is_iface_nominal((tc_sem *)y->type) ? TC_RULE_TYPE_MISMATCH : TC_RULE_TYPE_MISMATCH,
                     "initializer does not satisfy the declared type");
                diag_explain(cc, it, (tc_sem *)y->type);
            }
            leave_decl_src(cc, psrc);
        }
        tl_body_unit = sav_unit;
        cc->scope = saved;
    }
    {   /* bind fn sigs UNDER the ns scope: an inferred return may read sibling consts/fns */
        tc_scope *saved = cc->scope; cc->scope = s;
        for (int i = 0; i < s->nsyms; i++)
            if (s->syms[i].kind == TC_SYM_FN && s->syms[i].decl)
                s->syms[i].type = fn_sig(cc, s->syms[i].decl);
        cc->scope = saved;
    }
    return s;
}

/* The member scope of namespace `ns` (chained through its parents down to `g`) */
static tc_scope *scope_for_namespace(tc_check *cc, tc_scope *g, tc_decl *ns) {
    tc_scope *parent = ns->parent_ns ? scope_for_namespace(cc, g, ns->parent_ns) : g;
    return ns_member_scope(cc, parent, ns);
}
