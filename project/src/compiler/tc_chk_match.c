/**
 * tc_chk_match.c - Patterns and the arm-shaped constructs: how a pattern is classified (a type test or a capture), what
 * it binds, whether the arms are exhaustive and reachable (TCE11001 / TCW11801 / TCW11801 / TCW11800), and the `match` and `select`
 * forms themselves in both expression and statement position.
 */
#include "tc_chk.h"

/* Bind the variables a match pattern introduces into `sc`, inferring their types
 * from the matched value `target`: array `[a, …, ...rest]` → element / array type,
 * tuple `(a, b)` → member types, variant-ctor `Ok(v)` → ctor param type, struct
 * `{x, y}` / `{x: sub}` → field types. */
/* THE classification of a bare-name pattern: `Dog { … }` where `Dog` resolves to a TYPE in the
 * pattern's scope is a runtime TYPE TEST (`x is Dog`), anything else is a capture. Decided once, here,
 * and STAMPED on the pattern node (`pat->rdecl`) so narrowing and codegen read the same answer — a
 * local binding shadowing a type name is a capture to both. Returns the type decl or NULL. */

/* Does the constructor `cn` of the variant `qd` name the same constructor in the scrutinee's variant `vd`
 * (spec §3.3.3, different constructors do not fit one another)? The same declaration, or another
 * variant whose constructor of that name has the same payload (names and types) in the same order. */
int variant_ctor_compatible(tc_check *cc, tc_decl *vd, tc_decl *qd, const char *cn, int cl) {
    if (!qd || qd == vd) return 1;
    if (!vd || qd->kind != TC_D_TYPE || !qd->aliased || qd->aliased->kind != TC_T_VARIANT ||
        vd->kind != TC_D_TYPE || !vd->aliased || vd->aliased->kind != TC_T_VARIANT) return 1;
    tc_vctor *a = NULL, *b = NULL;
    for (int i = 0; i < vd->aliased->nctors; i++) if (name_eq(vd->aliased->ctors[i].name, vd->aliased->ctors[i].namelen, cn, cl)) { a = &vd->aliased->ctors[i]; break; }
    for (int i = 0; i < qd->aliased->nctors; i++) if (name_eq(qd->aliased->ctors[i].name, qd->aliased->ctors[i].namelen, cn, cl)) { b = &qd->aliased->ctors[i]; break; }
    if (!a || !b || a->nparams != b->nparams) return 0;
    for (int i = 0; i < a->nparams; i++) {
        if (!name_eq(a->params[i].name, a->params[i].namelen, b->params[i].name, b->params[i].namelen)) return 0;
        tc_sem *ta = a->params[i].type ? lower_decl_type(cc, vd, a->params[i].type) : NULL;
        tc_sem *tb = b->params[i].type ? lower_decl_type(cc, qd, b->params[i].type) : NULL;
        if (ta != tb) return 0;
    }
    return 1;
}

static tc_sem *pat_ctor_param_type(tc_check *cc, tc_decl *vd, tc_sem *base, tc_vctor *ctor, int i);

/* Spec 3.3.3: a constructor of `src` that `t` has with the same payload passes `src is t`. */
is_answer variant_is_answer(tc_check *cc, tc_sem *src, tc_sem *t) {
    tc_decl *sd = (tc_decl *)src->decl, *td = (tc_decl *)t->decl;
    int yes = 0, no = 0;
    for (int i = 0; i < sd->aliased->nctors; i++) {
        tc_vctor *a = &sd->aliased->ctors[i], *b = NULL;
        if (src->ctor && !name_eq(src->ctor, src->ctorlen, a->name, a->namelen)) continue;
        if (!t->ctor || name_eq(t->ctor, t->ctorlen, a->name, a->namelen))
            for (int k = 0; k < td->aliased->nctors && !b; k++)
                if (name_eq(td->aliased->ctors[k].name, td->aliased->ctors[k].namelen, a->name, a->namelen)) b = &td->aliased->ctors[k];
        int same = b && a->nparams == b->nparams;
        for (int p = 0; same && p < a->nparams; p++)
            same = name_eq(a->params[p].name, a->params[p].namelen, b->params[p].name, b->params[p].namelen) &&
                   pat_ctor_param_type(cc, sd, src, a, p) == pat_ctor_param_type(cc, td, t, b, p);
        if (same) yes++; else no++;
    }
    return !yes ? IS_NEVER : !no ? IS_ALWAYS : IS_AT_RUNTIME;
}

/* The variant declaration a qualified constructor name (`V.Ctor`, `ns.V.Ctor`) names, or NULL for a bare name. */
tc_decl *ctor_qualifier_decl(tc_check *cc, tc_expr *callee) {
    if (!callee || callee->kind != TC_E_MEMBER || !callee->a || !cc->scope) return NULL;
    tc_expr *q = callee->a;
    while (q->kind == TC_E_MEMBER && q->a) q = q->a;       /* a namespace path: its last segment is the variant */
    tc_sym *s = q->kind == TC_E_IDENT ? tc_scope_lookup(cc->scope, q->name, q->namelen) : NULL;
    if (s && s->kind == TC_SYM_TYPE && s->decl) return s->decl;
    if (callee->a->kind == TC_E_MEMBER && callee->a->a) {   /* `ns.V.Ctor`: the member's own type */
        tc_sem *t = type_of(cc, callee->a);
        if (t && t->kind == TCS_NOMINAL && t->decl) return (tc_decl *)t->decl;
    }
    return NULL;
}

static tc_decl *pattern_type_decl(tc_check *cc, tc_scope *sc, tc_expr *pat) {
    if (!pat || pat->kind != TC_E_IDENT) return NULL;
    if (pat->rdecl) return (tc_decl *)pat->rdecl;
    tc_sym *ex = sc ? tc_scope_lookup(sc, pat->name, pat->namelen) : NULL;
    if (ex && ex->kind == TC_SYM_TYPE && ex->decl && tc_sym_in_reach(ex)) { pat->rdecl = ex->decl; return ex->decl; }
    return NULL;
}

static tc_decl *pat_decl_of(tc_sem *t, int kind);

static tc_decl *pat_member_type(tc_check *cc, tc_expr *pat, tc_sem *base) {
    if (!pat || pat->kind != TC_E_MEMBER || pat->op == TC_TOK_QDOT) return NULL;
    if (pat_decl_of(base, TC_T_VARIANT) || pat_decl_of(base, TC_T_ENUM)) return NULL;
    return member_type_receiver(cc, pat);
}

static const char *pat_type_key(tc_check *cc, tc_expr *pat) {
    char buf[32];
    int n = snprintf(buf, sizeof buf, "t%p", pat->pat_type);
    char *k = tc_arena_alloc(cc->scratch, (size_t)n + 1);
    memcpy(k, buf, (size_t)n + 1);
    return k;
}

/* A type pattern is the test `value is T` (spec 2.11.5): the name as written, with its path and type
 * arguments, is checked and lowered as a written type, and the result is stamped on the pattern. */
static void pat_stamp_type(tc_check *cc, tc_expr *pat) {
    tc_type *w = tc_arena_alloc(cc->scratch, sizeof *w);
    memset(w, 0, sizeof *w);
    w->kind = TC_T_NAME; w->line = pat->line; w->col = pat->col;
    int total = 0, depth = 0;
    for (const tc_expr *q = pat; q; q = q->kind == TC_E_MEMBER ? q->a : NULL) { total += q->namelen + 1; depth++; }
    char *dotted = tc_arena_alloc(cc->scratch, (size_t)total + 1);
    int at = total - 1;
    for (const tc_expr *q = pat; q; q = q->kind == TC_E_MEMBER ? q->a : NULL) {
        at -= q->namelen; memcpy(dotted + at, q->name, (size_t)q->namelen);
        if (--depth > 0) dotted[--at] = '.';
    }
    dotted[total - 1] = 0;
    w->name = dotted; w->namelen = total - 1;
    w->gargs = pat->tlist; w->ngargs = pat->ntlist;
    int before = cc->errors;
    check_type_ann(cc, w);
    pat->pat_type = cc->errors == before ? tc_lower_type_scoped(cc->sem, cc->scope, w) : P(cc, TCS_ERROR);
}

/* The names one pattern binds, in binding order, with their types. */
typedef struct pat_set { const char **names; int *lens; tc_sem **types; int n, cap; int readonly; } pat_set;

static void pat_add_name(tc_check *cc, tc_scope *sc, tc_expr *at, const char *name, int len, tc_sem *t, pat_set *ps) {
    for (int i = 0; i < ps->n; i++)
        if (name_eq(ps->names[i], ps->lens[i], name, len)) {
            diag(cc, at, TC_RULE_PATTERN_DUPLICATE_BINDING, "pattern binds '%.*s' more than once", len, name);
            return;
        }
    if (ps->n == ps->cap) {
        int cap = ps->cap ? ps->cap * 2 : 8;
        const char **nn = tc_arena_alloc(cc->scratch, sizeof(char *) * (size_t)cap);
        int *nl = tc_arena_alloc(cc->scratch, sizeof(int) * (size_t)cap);
        tc_sem **nt = tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * (size_t)cap);
        if (ps->n) {
            memcpy(nn, ps->names, sizeof(char *) * (size_t)ps->n);
            memcpy(nl, ps->lens, sizeof(int) * (size_t)ps->n);
            memcpy(nt, ps->types, sizeof(tc_sem *) * (size_t)ps->n);
        }
        ps->names = nn; ps->lens = nl; ps->types = nt; ps->cap = cap;
    }
    tc_sym *y = tc_scope_add(sc, TC_SYM_VAR, name, len, NULL);
    y->type = t ? (ps->readonly ? tc_sem_const(cc->sem, t) : t) : P(cc, TCS_ANY);
    y->is_iter = 1;                                  /* pattern bindings are immutable (TCE192 on assignment) */
    record_type(cc, name, len, at->line, (tc_sem *)y->type);
    ps->names[ps->n] = name; ps->lens[ps->n] = len; ps->types[ps->n] = (tc_sem *)y->type; ps->n++;
}

/* A subject whose shape is not known here: the pattern's own check waits for an instance. */
static int pat_open_subject(tc_sem *t) {
    return !t || t->kind == TCS_ANY || t->kind == TCS_ERROR || t->kind == TCS_NAMED || t->kind == TCS_UNION ||
           t->kind == TCS_JOIN || t->kind == TCS_NEVER || t->kind == TCS_NULL;
}

static tc_decl *pat_decl_of(tc_sem *t, int kind) {
    tc_decl *d = t && t->kind == TCS_NOMINAL ? (tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && (int)d->aliased->kind == kind ? d : NULL;
}


static int pat_is_struct(tc_sem *t) {
    return t && (t->kind == TCS_STRUCT || (t->kind == TCS_NOMINAL && sem_is_value_struct(t)));
}

static tc_sem *pat_bound_subject(tc_check *cc, tc_sem *t) {
    tc_sem *base = t && t->kind == TCS_NULLABLE ? t->elem : t;
    tc_sem *bound = base && base->kind == TCS_NAMED ? generic_constraint(cc, base) : NULL;
    tc_sem *bb = bound && bound->kind == TCS_NULLABLE ? bound->elem : bound;
    if (!pat_decl_of(bb, TC_T_VARIANT) && !pat_decl_of(bb, TC_T_ENUM) && !pat_is_struct(bb)) return t;
    return t->kind == TCS_NULLABLE ? tc_sem_nullable(cc->sem, bound) : bound;
}

/* The value of an integer literal token: any base, digit separators, no suffix. */
static uint64_t pat_int_value(const tc_token *tok) {
    unsigned base = tok->num_base ? tok->num_base : 10;
    uint32_t i = base == 10 ? 0 : 2, end = tok->len - (tok->num_suffix ? 1u : 0u);
    uint64_t value = 0;
    for (; i < end; i++) {
        unsigned char ch = (unsigned char)tok->start[i];
        if (ch == '_') continue;
        value = value * base + (ch <= '9' ? ch - '0' : (ch | 32u) - 'a' + 10u);
    }
    return value;
}

static int pat_int_in_range(const tc_expr *lit, int negative, tc_sem_kind k) {
    uint64_t v = pat_int_value(&lit->tok);
    if (k == TCS_BYTE) return !negative && v <= 255;
    if (k == TCS_UINT) return !negative || v == 0;
    if (k == TCS_INT) return v <= (uint64_t)INT64_MAX + (negative ? 1u : 0u);
    return 1;
}

/* Can the literal `pat` equal a value of `base`? Numbers adapt to the subject and must fit it; a
 * string must be one of a string union's members. */
static int pat_literal_fits(tc_check *cc, tc_expr *pat, tc_sem *base) {
    tc_expr *lit = pat;
    int negative = 0;
    if (lit->kind == TC_E_UNARY) { negative = lit->op == TC_TOK_MINUS; lit = lit->a; }
    if (!lit) return 0;
    switch (lit->kind) {
        case TC_E_INT:
            return is_num(base->kind) && pat_int_in_range(lit, negative, base->kind) && assignable_ctx(cc, pat, type_of(cc, pat), base);
        case TC_E_FLOAT: case TC_E_DOUBLE:
            return base->kind == TCS_F32 || base->kind == TCS_F64;
        case TC_E_BOOL:
            return base->kind == TCS_BOOL;
        case TC_E_STR: {
            if (base->kind == TCS_STRING) return 1;
            tc_decl *sd = pat_decl_of(base, TC_T_STRENUM);
            if (!sd) return 0;
            for (int i = 0; i < sd->aliased->nsenum; i++)
                if (name_eq(sd->aliased->senum[i], sd->aliased->senumlens[i], lit->tok.start, (int)lit->tok.len)) return 1;
            return 0;
        }
        default: return 0;
    }
}

static tc_vctor *pat_find_ctor(tc_decl *vd, const char *cn, int cl) {
    for (int i = 0; i < vd->aliased->nctors; i++)
        if (name_eq(vd->aliased->ctors[i].name, vd->aliased->ctors[i].namelen, cn, cl)) return &vd->aliased->ctors[i];
    return NULL;
}

static tc_sem *pat_ctor_param_type(tc_check *cc, tc_decl *vd, tc_sem *base, tc_vctor *ctor, int i) {
    if (i >= ctor->nparams || !ctor->params[i].type) return NULL;
    tc_sem *pt = lower_decl_type(cc, vd, ctor->params[i].type);
    if (vd->ngenerics > 0 && base->nmembers > 0) {
        tc_gbind b[16]; int nb = vd->ngenerics > 16 ? 16 : vd->ngenerics;
        for (int g = 0; g < nb; g++) { b[g].name = vd->generics[g].name; b[g].len = vd->generics[g].namelen; b[g].type = (g < base->nmembers) ? base->members[g] : NULL; }
        pt = tc_subst(cc->sem, pt, b, nb);
    }
    return pt;
}

/* `V.C` / `Ctor` / `E.A` against the subject: the constructor or case must belong to it. Returns the
 * constructor of a variant subject, NULL otherwise. */
static tc_vctor *pat_check_named(tc_check *cc, tc_expr *pat, tc_expr *callee, tc_sem *base, const char *cn, int cl) {
    tc_decl *vd = pat_decl_of(base, TC_T_VARIANT), *ed = pat_decl_of(base, TC_T_ENUM);
    tc_decl *qd = ctor_qualifier_decl(cc, callee);
    int by_member = callee && callee->kind == TC_E_MEMBER && callee->a;
    if (by_member && callee->a->kind == TC_E_IDENT && cc->scope) {       /* the qualifying type is a name in reach (spec 2.1.5) */
        tc_sym *qs = tc_scope_lookup(cc->scope, callee->a->name, callee->a->namelen);
        if (qs && qs->kind == TC_SYM_TYPE && !name_visible(cc, qs))
            diag(cc, callee->a, TC_RULE_TCE001, "'%.*s' is defined in another module and not imported here", callee->a->namelen, callee->a->name);
    }
    if ((vd || ed) && by_member && !member_type_receiver(cc, callee->a)) {
        diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "pattern '.%.*s' is not qualified by a type: %s is written with its type's name, '%.*s.%.*s'",
             cl, cn, vd ? "a constructor" : "an enum case", (vd ? vd : ed)->namelen, (vd ? vd : ed)->name, cl, cn);
        return NULL;
    }
    if (!vd && !ed && by_member && !member_type_receiver(cc, callee->a) && !namespace_of_path(cc, callee->a)) {
        diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "pattern '.%.*s' reads a member of a value: a pattern is not an expression", cl, cn);
        return NULL;
    }
    if (vd) {
        tc_vctor *ctor = pat_find_ctor(vd, cn, cl);
        if (!ctor) { diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "variant '%.*s' has no constructor '%.*s'", vd->namelen, vd->name, cl, cn); return NULL; }
        if (qd && !variant_ctor_compatible(cc, vd, qd, cn, cl)) {
            diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "pattern '%.*s.%.*s' names a constructor of another variant than the subject's", qd->namelen, qd->name, cl, cn);
            return NULL;
        }
        return ctor;
    }
    if (ed) {
        int found = 0;
        for (int i = 0; i < ed->aliased->necases; i++) found |= name_eq(ed->aliased->ecases[i].name, ed->aliased->ecases[i].namelen, cn, cl);
        tc_sem *qs = by_member ? member_receiver_type(cc, callee->a) : NULL;
        if (qs && qs->kind == TCS_NOMINAL && qs->decl) qd = (tc_decl *)qs->decl;
        if (!found || (qd && qd != ed && qd->aliased && qd->aliased->kind == TC_T_ENUM && !tc_enum_decls_identical(qd, ed)))
            diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "pattern '%.*s' is not a case of enum '%.*s'", cl, cn, ed->namelen, ed->name);
        else if (qd && qd->aliased && qd->aliased->kind == TC_T_ENUM && pat->kind == TC_E_MEMBER) pat->enum_case = ed;
        return NULL;
    }
    tc_sem *pt = type_of(cc, pat);                   /* a constant reached through a member */
    if (pt && pt->kind != TCS_ERROR && (pat_decl_of(pt, TC_T_ENUM) || !assignable_ctx(cc, pat, pt, base)))
        diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "pattern '%.*s' cannot match this subject", cl, cn);
    return NULL;
}

/* Every field of a struct type, with its type. */
static int pat_struct_fields(tc_check *cc, tc_sem *t, const char ***names, int **lens, tc_sem ***types) {
    if (t->kind == TCS_STRUCT) { *names = (const char **)t->fnames; *lens = t->fnamelens; *types = t->members; return t->nmembers; }
    tc_type *body = ((tc_decl *)t->decl)->aliased;
    int n = body->nfields;
    size_t c = (size_t)(n > 0 ? n : 1);
    *names = tc_arena_alloc(cc->scratch, sizeof(char *) * c);
    *lens = tc_arena_alloc(cc->scratch, sizeof(int) * c);
    *types = tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * c);
    for (int i = 0; i < n; i++) {
        (*names)[i] = body->fields[i].name; (*lens)[i] = body->fields[i].namelen;
        (*types)[i] = member_type(cc, NULL, t, body->fields[i].name, body->fields[i].namelen);
    }
    return n;
}

static void bind_pattern(tc_check *cc, tc_scope *sc, tc_expr *pat, tc_sem *target, pat_set *ps);

static int pat_takes_all(const tc_expr *p) {
    return p->kind == TC_E_WILDCARD || (p->kind == TC_E_IDENT && !p->rdecl && !p->pat_ctor);
}

/* A rest position holds one name or `_`: returns whether `operand` does. */
static int pat_rest_operand_ok(tc_check *cc, tc_expr *operand) {
    if (!operand) return 0;
    if (operand->kind == TC_E_WILDCARD) return 1;
    return operand->kind == TC_E_IDENT && !pattern_type_decl(cc, cc->scope, operand);
}

/* Struct pattern `{x, y: sub, ...rest}` against `target`. */
static void bind_struct_pattern(tc_check *cc, tc_scope *sc, tc_expr *pat, tc_sem *target, pat_set *ps) {
    int known = pat_is_struct(target);
    if (!known && !pat_open_subject(target)) {
        diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "a struct pattern needs a non-null struct subject");
        target = NULL;
    }
    const char **fn = NULL; int *fl = NULL; tc_sem **ft = NULL; int nf = known ? pat_struct_fields(cc, target, &fn, &fl, &ft) : 0;
    char *listed = cov_alloc(cc, nf);
    int nlisted = 0;
    for (int i = 0; i < pat->nlist; i++) {
        tc_expr *val = pat->list[i];
        if (pat->fspread && pat->fspread[i]) {
            if (i != pat->nlist - 1 || nlisted == 0 || !pat_rest_operand_ok(cc, val)) {
                diag(cc, val ? val : pat, TC_RULE_PATTERN_BAD_REST, "a struct remainder is one final '...name' or '..._' after at least one field");
                continue;
            }
            if (val->kind != TC_E_IDENT) continue;
            size_t rc = (size_t)(nf > 0 ? nf : 1);
            const char **rn = tc_arena_alloc(cc->scratch, sizeof(*rn) * rc); int *rl = tc_arena_alloc(cc->scratch, sizeof(*rl) * rc);
            tc_sem **rt = tc_arena_alloc(cc->scratch, sizeof(*rt) * rc); int nr = 0;
            for (int f = 0; f < nf; f++)
                if (!listed[f]) { rn[nr] = fn[f]; rl[nr] = fl[f]; rt[nr] = ft[f]; nr++; }
            pat_add_name(cc, sc, val, val->name, val->namelen, known ? tc_sem_struct(cc->sem, rn, rl, rt, nr) : NULL, ps);
            continue;
        }
        int named = pat->fnames && pat->fnames[i] && !tc_struct_item_bare(pat, i);
        const char *fname = named ? pat->fnames[i] : (val && val->kind == TC_E_IDENT ? val->name : NULL);
        int flen = named ? pat->fnamelens[i] : (fname ? val->namelen : 0);
        if (!fname) { diag(cc, val ? val : pat, TC_RULE_PATTERN_TYPE_MISMATCH, "a struct pattern field needs a name"); continue; }
        nlisted++;
        int dup = 0;
        for (int j = 0; j < i && !dup; j++) {
            if (pat->fspread && pat->fspread[j]) continue;
            tc_expr *other = pat->list[j];
            const char *on = pat->fnames && pat->fnames[j] ? pat->fnames[j] : (other && other->kind == TC_E_IDENT ? other->name : NULL);
            int ol = pat->fnames && pat->fnames[j] ? pat->fnamelens[j] : (on ? other->namelen : 0);
            dup = on && name_eq(on, ol, fname, flen);
        }
        if (dup) { diag(cc, val, TC_RULE_PATTERN_DUPLICATE_FIELD, "struct pattern lists field '%.*s' more than once", flen, fname); continue; }
        tc_sem *fty = NULL;
        int found = !known;
        for (int f = 0; f < nf; f++)
            if (name_eq(fn[f], fl[f], fname, flen)) { fty = ft[f]; listed[f] = 1; found = 1; break; }
        if (!found) diag(cc, val, TC_RULE_MEMBER_UNKNOWN, "struct has no field '%.*s'", flen, fname);
        if (named) bind_pattern(cc, sc, val, fty, ps);
        else pat_add_name(cc, sc, val, fname, flen, fty, ps);
    }
}

static void bind_pattern_at(tc_check *cc, tc_scope *sc, tc_expr *pat, tc_sem *target, pat_set *ps);

static void bind_pattern(tc_check *cc, tc_scope *sc, tc_expr *pat, tc_sem *target, pat_set *ps) {
    if (pat && pat->const_mark)
        diag(cc, pat, TC_RULE_TYPE_CONST_IN_TEST, "a pattern tests the run-time type: write it without 'const'; the value's restriction is kept");
    int outer = ps->readonly;
    ps->readonly = outer || sem_readonly(target);
    bind_pattern_at(cc, sc, pat, target, ps);
    ps->readonly = outer;
}

static void bind_pattern_at(tc_check *cc, tc_scope *sc, tc_expr *pat, tc_sem *target, pat_set *ps) {
    if (!pat) return;
    tc_sem *base = target && target->kind == TCS_NULLABLE ? target->elem : target;
    if (pat->kind != TC_E_IDENT && pat->kind != TC_E_WILDCARD) {
        tc_sem *bound = pat_bound_subject(cc, target);
        if (bound != target) { target = bound; base = target->kind == TCS_NULLABLE ? target->elem : target; }
    }
    int open = pat_open_subject(base);
    switch (pat->kind) {
        case TC_E_WILDCARD: break;
        case TC_E_IDENT: {
            /* a pattern that names a type is a *type match*, not a capture — it must not shadow the
             * type as a variable (`match x { Animal { … Animal+1 … } }` → Animal stays the interface
             * type, so arithmetic on it errors) */
            if (pattern_type_decl(cc, cc->scope, pat)) { pat_stamp_type(cc, pat); break; }
            pat_add_name(cc, sc, pat, pat->name, pat->namelen, target, ps);
            break;
        }
        case TC_E_ARRAY: {
            if (target && target->kind != TCS_ARRAY && !pat_open_subject(target))
                diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "an array pattern needs a non-null array subject");
            tc_sem *elem = (target && target->kind == TCS_ARRAY) ? target->elem : P(cc, TCS_ANY);
            for (int i = 0; i < pat->nlist; i++) {
                tc_expr *pe = pat->list[i];
                if (pe->kind == TC_E_UNARY && pe->op == TC_TOK_ELLIPSIS) {
                    if (i != pat->nlist - 1 || !pat_rest_operand_ok(cc, pe->a))
                        diag(cc, pe, TC_RULE_PATTERN_BAD_REST, "an array rest is one final '...name' or '..._'");
                    else if (pe->a->kind == TC_E_IDENT) pat_add_name(cc, sc, pe->a, pe->a->name, pe->a->namelen, target, ps);
                }
                else bind_pattern(cc, sc, pe, elem, ps);
            }
            break;
        }
        case TC_E_TUPLE:
            for (int i = 0; i < pat->nlist; i++) {
                tc_sem *mt = (target && target->kind == TCS_TUPLE && i < target->nmembers) ? target->members[i] : NULL;
                bind_pattern(cc, sc, pat->list[i], mt, ps);
            }
            break;
        case TC_E_CALL: {                        /* variant constructor pattern `V.C(x)` */
            tc_expr *callee = pat->a;
            tc_vctor *ctor = NULL;
            tc_decl *vd = pat_decl_of(base, TC_T_VARIANT);
            if (callee && callee->kind == TC_E_IDENT) {   /* a bare name is never a constructor: the payload is still typed */
                if (vd) diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "'%.*s' is not a type: a constructor pattern names its variant, write '%.*s.%.*s'",
                             callee->namelen, callee->name, vd->namelen, vd->name, callee->namelen, callee->name);
                else diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "'%.*s' is not a type: a constructor pattern names its variant", callee->namelen, callee->name);
                if (vd) ctor = pat_find_ctor(vd, callee->name, callee->namelen);
            } else if (callee && callee->kind == TC_E_MEMBER) {
                if (vd) ctor = pat_check_named(cc, pat, callee, base, callee->name, callee->namelen);
                else if (!open) diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "a constructor pattern needs a variant subject");
            } else diag(cc, pat, TC_RULE_SYNTAX_INVALID_SOURCE, "a call is not a pattern");
            if (ctor && pat->nlist != ctor->nparams)
                diag(cc, pat, TC_RULE_PATTERN_CONSTRUCTOR_ARITY, "constructor '%.*s' takes %d pattern(s), got %d", ctor->namelen, ctor->name, ctor->nparams, pat->nlist);
            for (int i = 0; i < pat->nlist; i++)
                bind_pattern(cc, sc, pat->list[i], ctor ? pat_ctor_param_type(cc, vd, base, ctor, i) : NULL, ps);
            if (ctor) {
                pat->pat_ctor = ctor; pat->pat_variant = vd; pat->pat_whole = 1;
                for (int i = 0; i < pat->nlist; i++) pat->pat_whole &= pat_takes_all(pat->list[i]);
            }
            break;
        }
        case TC_E_MEMBER:
            if (pat_member_type(cc, pat, base)) { pat_stamp_type(cc, pat); break; }
            if (!open) {
                tc_vctor *ctor = pat_check_named(cc, pat, pat, base, pat->name, pat->namelen);
                if (ctor) { pat->pat_ctor = ctor; pat->pat_variant = pat_decl_of(base, TC_T_VARIANT); pat->pat_whole = 1; }
            }
            break;
        case TC_E_STRUCT:
            bind_struct_pattern(cc, sc, pat, target, ps);
            break;
        case TC_E_NULL:
            if (!open && (!target || target->kind != TCS_NULLABLE))
                diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "a 'null' pattern needs a nullable subject");
            break;
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_STR: case TC_E_BOOL: case TC_E_UNARY:
            if (pat->kind == TC_E_UNARY && !(pat->op == TC_TOK_MINUS && pat->a &&
                (pat->a->kind == TC_E_INT || pat->a->kind == TC_E_FLOAT || pat->a->kind == TC_E_DOUBLE)))
                diag(cc, pat, TC_RULE_SYNTAX_INVALID_SOURCE, "this expression is not a pattern");
            else if (!open && !pat_literal_fits(cc, pat, base))
                diag(cc, pat, TC_RULE_PATTERN_TYPE_MISMATCH, "this literal cannot match the subject's type");
            break;
        default:
            diag(cc, pat, TC_RULE_SYNTAX_INVALID_SOURCE, "this expression is not a pattern");
            break;
    }
}

/* One arm's patterns: the first binds into the arm scope `as`; each alternative binds aside and must
 * give the same names with identical types. */
static tc_sem *null_arm_target(tc_check *cc, const tc_expr *pat, const tc_expr *subject, tc_sem *target) {
    if (!pat || pat->kind != TC_E_NULL || !subject || subject->kind != TC_E_IDENT || !cc->scope) return target;
    tc_sym *y = tc_scope_lookup(cc->scope, subject->name, subject->namelen);
    tc_sem *d = y ? (tc_sem *)(y->decl_type ? y->decl_type : y->type) : NULL;
    return d && d->kind == TCS_NULLABLE ? d : target;
}

static void bind_arm_patterns(tc_check *cc, tc_scope *as, tc_expr *pat, tc_expr **alts, int nalts, tc_expr *subject, tc_sem *target) {
    pat_set first = {0};
    bind_pattern(cc, as, pat, null_arm_target(cc, pat, subject, target), &first);
    for (int k = 0; k < nalts; k++) {
        pat_set alt = {0};
        bind_pattern(cc, tc_scope_new(cc->scratch, cc->scope), alts[k], null_arm_target(cc, alts[k], subject, target), &alt);
        int same = alt.n == first.n;
        for (int i = 0; i < alt.n && same; i++) {
            int found = 0;
            for (int j = 0; j < first.n && !found; j++)
                found = name_eq(alt.names[i], alt.lens[i], first.names[j], first.lens[j]) && alt.types[i] == first.types[j];
            same = found;
        }
        if (!same) diag(cc, alts[k], TC_RULE_PATTERN_ALTERNATIVE_BINDINGS, "alternative patterns must bind the same names with identical types");
    }
}

/* ---- coverage (spec 2.11.6): a pattern is reduced to a catch-all or a head with sub-patterns ---- */
typedef struct cov_pat {
    int wild;                    /* matches everything at its position */
    int ctor;                    /* finite head: the index of the case or constructor */
    const char *key;             /* open head: the value tested */
    int rest;                    /* array head: `[p…, ...r]`, any length from nargs up */
    int nargs; struct cov_pat **args;
} cov_pat;

enum { COV_FINITE, COV_ARRAY, COV_OPEN };
enum { COV_NULL_CASE = 0, COV_SOME_CASE = 1 };

static cov_pat cov_wild = { .wild = 1 };

static cov_pat *cov_head(tc_check *cc, int ctor, const char *key, int rest, int nargs) {
    cov_pat *p = tc_arena_alloc(cc->scratch, sizeof(cov_pat));
    memset(p, 0, sizeof(*p));
    p->ctor = ctor; p->key = key; p->rest = rest; p->nargs = nargs;
    p->args = tc_arena_alloc(cc->scratch, sizeof(cov_pat *) * (size_t)(nargs > 0 ? nargs : 1));
    for (int i = 0; i < nargs; i++) p->args[i] = &cov_wild;
    return p;
}

/* The heads of `t`: a finite count, or COV_ARRAY / COV_OPEN. `only` is the one constructor a narrowed
 * variant value can still hold, or -1. */
static int cov_domain(tc_check *cc, tc_sem *t, int *n, int *only) {
    *n = 0; *only = -1;
    t = pat_bound_subject(cc, t);
    if (!t) return COV_OPEN;
    if (t->kind == TCS_ARRAY) return COV_ARRAY;
    if (t->kind == TCS_NULLABLE || t->kind == TCS_BOOL) { *n = 2; return COV_FINITE; }
    if (t->kind == TCS_NULL || t->kind == TCS_TUPLE || pat_is_struct(t)) { *n = 1; return COV_FINITE; }
    tc_decl *d;
    if ((d = pat_decl_of(t, TC_T_ENUM))) { *n = d->aliased->necases; return COV_FINITE; }
    if ((d = pat_decl_of(t, TC_T_STRENUM))) { *n = d->aliased->nsenum; return COV_FINITE; }
    if ((d = pat_decl_of(t, TC_T_VARIANT))) {
        *n = d->aliased->nctors;
        if (t->ctor)
            for (int i = 0; i < *n; i++)
                if (name_eq(d->aliased->ctors[i].name, d->aliased->ctors[i].namelen, t->ctor, t->ctorlen)) *only = i;
        return COV_FINITE;
    }
    return COV_OPEN;
}

/* The types under head `c` of the finite type `t`; returns how many. */
static int cov_arg_types(tc_check *cc, tc_sem *t, int c, tc_sem ***types) {
    t = pat_bound_subject(cc, t);
    if (t->kind == TCS_NULLABLE) {
        if (c != COV_SOME_CASE) return 0;
        *types = tc_arena_alloc(cc->scratch, sizeof(tc_sem *));
        (*types)[0] = t->elem;
        return 1;
    }
    if (t->kind == TCS_TUPLE) { *types = t->members; return t->nmembers; }
    if (pat_is_struct(t)) {
        const char **fn; int *fl;
        return pat_struct_fields(cc, t, &fn, &fl, types);
    }
    tc_decl *vd = pat_decl_of(t, TC_T_VARIANT);
    if (!vd) return 0;
    tc_vctor *ctor = &vd->aliased->ctors[c];
    *types = tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * (size_t)(ctor->nparams > 0 ? ctor->nparams : 1));
    for (int i = 0; i < ctor->nparams; i++) (*types)[i] = pat_ctor_param_type(cc, vd, t, ctor, i);
    return ctor->nparams;
}

static const char *cov_copy_key(tc_check *cc, const char *text, size_t len) {
    char *k = tc_arena_alloc(cc->scratch, len + 1);
    memcpy(k, text, len);
    k[len] = 0;
    return k;
}

/* The value a numeric literal tests: equal values give equal keys, whatever the spelling. */
static const char *cov_number_key(tc_check *cc, tc_expr *pat, tc_sem *t) {
    tc_expr *lit = pat;
    int negative = 0;
    if (lit->kind == TC_E_UNARY) { negative = lit->op == TC_TOK_MINUS; lit = lit->a; }
    char buf[64];
    int as_float = t && (t->kind == TCS_F32 || t->kind == TCS_F64);
    if (lit->kind == TC_E_INT && !as_float) {
        uint64_t v = pat_int_value(&lit->tok);
        snprintf(buf, sizeof buf, "i%c%llu", negative && v ? '-' : '+', (unsigned long long)v);
        return cov_copy_key(cc, buf, strlen(buf));
    }
    double d;
    if (lit->kind == TC_E_INT) d = (double)pat_int_value(&lit->tok);
    else {
        char text[64]; size_t w = 0;
        for (uint32_t i = 0; i < lit->tok.len && w + 1 < sizeof text; i++)
            if (lit->tok.start[i] != '_') text[w++] = lit->tok.start[i];
        text[w] = 0;
        d = strtod(text, NULL);
    }
    if (negative) d = -d;
    snprintf(buf, sizeof buf, "n%.17g", d == 0 ? 0.0 : d);
    return cov_copy_key(cc, buf, strlen(buf));
}

/* Does a value of `t` always pass the pattern's type test? */
static int cov_total_type(tc_check *cc, tc_sem *t, tc_expr *pat) {
    tc_sem *pt = (tc_sem *)pat->pat_type;
    if (!pt || !t || pt->kind == TCS_ERROR) return 0;
    return tc_sem_unqual(cc->sem, t) == pt || is_answer_of(cc, t, pt) == IS_ALWAYS;
}

/* `pat` against the type `t`, or NULL when the pattern is in error: its errors are already reported. */
static cov_pat *cov_reduce(tc_check *cc, tc_expr *pat, tc_sem *t) {
    if (!pat || pat->kind == TC_E_WILDCARD) return &cov_wild;
    t = pat_bound_subject(cc, t);
    if (t && t->kind == TCS_NULLABLE) {
        if (pat->kind == TC_E_NULL) return cov_head(cc, COV_NULL_CASE, NULL, 0, 0);
        cov_pat *inner = cov_reduce(cc, pat, t->elem);
        if (!inner) return NULL;
        if (inner->wild && pat->kind == TC_E_IDENT && !pat->rdecl) return inner;
        cov_pat *some = cov_head(cc, COV_SOME_CASE, NULL, 0, 1);
        some->args[0] = inner;
        return some;
    }
    int dom, n, only;
    dom = cov_domain(cc, t, &n, &only);
    tc_decl *vd = pat_decl_of(t, TC_T_VARIANT);
    switch (pat->kind) {
        case TC_E_IDENT: {
            if (pat->rdecl) {
                if (cov_total_type(cc, t, pat)) return &cov_wild;
                return cov_head(cc, 0, pat_type_key(cc, pat), 0, 0);
            }
            return &cov_wild;
        }
        case TC_E_ARRAY: {
            if (dom != COV_ARRAY) return NULL;
            int rest = pat->nlist > 0 && pat->list[pat->nlist - 1]->kind == TC_E_UNARY;
            int k = pat->nlist - (rest ? 1 : 0);
            if (rest && k == 0) return &cov_wild;
            cov_pat *a = cov_head(cc, 0, NULL, rest, k);
            for (int i = 0; i < k; i++)
                if (!(a->args[i] = cov_reduce(cc, pat->list[i], t->elem))) return NULL;
            return a;
        }
        case TC_E_TUPLE: {
            if (!t || t->kind != TCS_TUPLE || pat->nlist != t->nmembers) return NULL;
            cov_pat *a = cov_head(cc, 0, NULL, 0, pat->nlist);
            for (int i = 0; i < pat->nlist; i++)
                if (!(a->args[i] = cov_reduce(cc, pat->list[i], t->members[i]))) return NULL;
            return a;
        }
        case TC_E_STRUCT: {
            if (!pat_is_struct(t)) return NULL;
            const char **fn; int *fl; tc_sem **ft;
            int nf = pat_struct_fields(cc, t, &fn, &fl, &ft);
            cov_pat *a = cov_head(cc, 0, NULL, 0, nf);
            for (int i = 0; i < pat->nlist; i++) {
                if ((pat->fspread && pat->fspread[i]) || !pat->fnames || !pat->fnames[i] || tc_struct_item_bare(pat, i)) continue;
                for (int f = 0; f < nf; f++)
                    if (name_eq(fn[f], fl[f], pat->fnames[i], pat->fnamelens[i]))
                        if (!(a->args[f] = cov_reduce(cc, pat->list[i], ft[f]))) return NULL;
            }
            return a;
        }
        case TC_E_CALL: {
            tc_expr *callee = pat->a;
            if (!vd || !callee) return NULL;
            for (int i = 0; i < n; i++) {
                tc_vctor *ctor = &vd->aliased->ctors[i];
                if (!name_eq(ctor->name, ctor->namelen, callee->name, callee->namelen)) continue;
                if (pat->nlist != ctor->nparams) return NULL;
                cov_pat *a = cov_head(cc, i, NULL, 0, ctor->nparams);
                for (int j = 0; j < ctor->nparams; j++)
                    if (!(a->args[j] = cov_reduce(cc, pat->list[j], pat_ctor_param_type(cc, vd, t, ctor, j)))) return NULL;
                return a;
            }
            return NULL;
        }
        case TC_E_MEMBER: {
            if (vd) {
                for (int i = 0; i < n; i++)
                    if (name_eq(vd->aliased->ctors[i].name, vd->aliased->ctors[i].namelen, pat->name, pat->namelen))
                        return cov_head(cc, i, NULL, 0, vd->aliased->ctors[i].nparams);
                return NULL;
            }
            tc_decl *ed = pat_decl_of(t, TC_T_ENUM);
            if (ed) {
                for (int i = 0; i < n; i++)
                    if (name_eq(ed->aliased->ecases[i].name, ed->aliased->ecases[i].namelen, pat->name, pat->namelen))
                        return cov_head(cc, i, NULL, 0, 0);
                return NULL;
            }
            tc_decl *td = pat_member_type(cc, pat, t);
            if (td) return cov_total_type(cc, t, pat) ? &cov_wild : cov_head(cc, 0, pat_type_key(cc, pat), 0, 0);
            char buf[96];
            snprintf(buf, sizeof buf, "m%.*s", pat->namelen < 80 ? pat->namelen : 80, pat->name);
            return cov_head(cc, 0, cov_copy_key(cc, buf, strlen(buf)), 0, 0);
        }
        case TC_E_NULL:
            return t && t->kind == TCS_NULL ? cov_head(cc, 0, NULL, 0, 0) : NULL;
        case TC_E_BOOL:
            if (!t || t->kind != TCS_BOOL) return NULL;
            return cov_head(cc, pat->tok.start[0] == 't' ? 1 : 0, NULL, 0, 0);
        case TC_E_STR: {
            tc_decl *sd = pat_decl_of(t, TC_T_STRENUM);
            if (sd) {
                for (int i = 0; i < n; i++)
                    if (name_eq(sd->aliased->senum[i], sd->aliased->senumlens[i], pat->tok.start, (int)pat->tok.len))
                        return cov_head(cc, i, NULL, 0, 0);
                return NULL;
            }
            char *k = tc_arena_alloc(cc->scratch, (size_t)pat->tok.len + 2);
            k[0] = 's'; memcpy(k + 1, pat->tok.start, pat->tok.len); k[pat->tok.len + 1] = 0;
            return cov_head(cc, 0, k, 0, 0);
        }
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_UNARY:
            if (dom != COV_OPEN || (pat->kind == TC_E_UNARY && !pat->a)) return NULL;
            return cov_head(cc, 0, cov_number_key(cc, pat, t), 0, 0);
        default:
            return NULL;
    }
}

static int cov_row_in_head(const cov_pat *p, int dom, const cov_pat *head, int len) {
    if (p->wild) return 1;
    if (dom == COV_ARRAY) return p->rest ? p->nargs <= len : p->nargs == len;
    if (dom == COV_OPEN) return p->key && head->key && strcmp(p->key, head->key) == 0;
    return p->ctor == head->ctor;
}

/* `row` with its first pattern replaced by that pattern's `arity` sub-patterns. */
static cov_pat **cov_open_row(tc_check *cc, cov_pat **row, int ncols, int arity) {
    int nn = arity + ncols - 1;
    cov_pat **out = tc_arena_alloc(cc->scratch, sizeof(cov_pat *) * (size_t)(nn > 0 ? nn : 1));
    for (int i = 0; i < arity; i++) out[i] = i < row[0]->nargs ? row[0]->args[i] : &cov_wild;
    for (int i = 1; i < ncols; i++) out[arity + i - 1] = row[i];
    return out;
}

static int cov_useful(tc_check *cc, cov_pat ***rows, int nrows, cov_pat **q, tc_sem **types, int ncols);

/* Keep the rows that can match head `head` (length `len` for an array) in the first column, opened. */
static int cov_under_head(tc_check *cc, cov_pat ***rows, int nrows, cov_pat **q, tc_sem **types, int ncols,
                          int dom, const cov_pat *head, int len) {
    tc_sem *t = types[0];
    tc_sem **argt = NULL;
    int arity = 0;
    if (dom == COV_ARRAY) {
        arity = len;
        argt = tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * (size_t)(len > 0 ? len : 1));
        for (int i = 0; i < len; i++) argt[i] = t->elem;
    } else if (dom == COV_FINITE) arity = cov_arg_types(cc, t, head->ctor, &argt);
    int nn = arity + ncols - 1;
    tc_sem **nt = tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * (size_t)(nn > 0 ? nn : 1));
    for (int i = 0; i < arity; i++) nt[i] = argt[i];
    for (int i = 1; i < ncols; i++) nt[arity + i - 1] = types[i];
    cov_pat ***out = tc_arena_alloc(cc->scratch, sizeof(cov_pat **) * (size_t)(nrows > 0 ? nrows : 1));
    int no = 0;
    for (int r = 0; r < nrows; r++)
        if (cov_row_in_head(rows[r][0], dom, head, len)) out[no++] = cov_open_row(cc, rows[r], ncols, arity);
    return cov_useful(cc, out, no, cov_open_row(cc, q, ncols, arity), nt, nn);
}

static int cov_useful(tc_check *cc, cov_pat ***rows, int nrows, cov_pat **q, tc_sem **types, int ncols) {
    if (nrows == 0) return 1;
    if (ncols == 0) return 0;
    int n, only, dom = cov_domain(cc, types[0], &n, &only);
    cov_pat *q0 = q[0];
    if (!q0->wild) {
        if (dom != COV_ARRAY) return cov_under_head(cc, rows, nrows, q, types, ncols, dom, q0, 0);
        if (!q0->rest) return cov_under_head(cc, rows, nrows, q, types, ncols, dom, q0, q0->nargs);
        int longest = q0->nargs;
        for (int r = 0; r < nrows; r++)
            if (!rows[r][0]->wild && rows[r][0]->nargs > longest) longest = rows[r][0]->nargs;
        for (int len = q0->nargs; len <= longest + 1; len++)
            if (cov_under_head(cc, rows, nrows, q, types, ncols, dom, q0, len)) return 1;
        return 0;
    }
    if (dom == COV_FINITE) {
        char *seen = cov_alloc(cc, n);
        for (int r = 0; r < nrows; r++)
            if (!rows[r][0]->wild) seen[rows[r][0]->ctor] = 1;
        int complete = 1;
        for (int c = 0; c < n; c++)
            if (!seen[c] && (only < 0 || c == only)) complete = 0;
        if (complete) {
            for (int c = 0; c < n; c++) {
                if (only >= 0 && c != only) continue;
                cov_pat head = { .ctor = c };
                if (cov_under_head(cc, rows, nrows, q, types, ncols, dom, &head, 0)) return 1;
            }
            return 0;
        }
    }
    cov_pat ***out = tc_arena_alloc(cc->scratch, sizeof(cov_pat **) * (size_t)nrows);
    int no = 0;
    for (int r = 0; r < nrows; r++)
        if (rows[r][0]->wild) out[no++] = rows[r] + 1;
    return cov_useful(cc, out, no, q + 1, types + 1, ncols - 1);
}

/* One match's coverage: warns on each arm earlier unguarded arms cover (`unreachable`), and returns
 * whether the unguarded arms cover the subject. `pats` / `alts` / `nalts` / `guarded` are per arm. */
static int cov_check_arms(tc_check *cc, tc_sem *tgt, int narms, tc_expr **pats, tc_expr ***alts, const int *nalts,
                          const char *guarded, tc_rule unreachable) {
    if (!tgt || tgt->kind == TCS_ERROR) return 1;
    int total = 0;
    for (int i = 0; i < narms; i++) total += 1 + nalts[i];
    cov_pat ***rows = tc_arena_alloc(cc->scratch, sizeof(cov_pat **) * (size_t)(total + 1));
    int nrows = 0, in_error = 0;
    tc_sem *types[1] = { tgt };
    for (int i = 0; i < narms; i++) {
        int first = nrows, useful = 0, reduced = 1;
        for (int k = -1; k < nalts[i]; k++) {
            cov_pat *cp = cov_reduce(cc, k < 0 ? pats[i] : alts[i][k], tgt);
            if (!cp) { reduced = 0; in_error = 1; continue; }
            cov_pat **row = tc_arena_alloc(cc->scratch, sizeof(cov_pat *));
            row[0] = cp;
            useful |= cov_useful(cc, rows, first, row, types, 1);
            if (!guarded[i]) rows[nrows++] = row;
        }
        if (reduced && !useful) diag(cc, pats[i], unreachable, "this arm is covered by earlier arms and never runs");
    }
    cov_pat *q = &cov_wild;
    return in_error || !cov_useful(cc, rows, nrows, &q, types, 1);
}

/* The arms of a match or select had no common type. Under an expected type (spec 2.9.20) each arm
 * is checked against it instead, with TCE30001 at the arm that does not fit, and the expression is
 * the expected type; a `??` hint only adapts literals, so there and without a target the common type
 * stays the rule (TCE09010). `bts` / `fits` are per arm; a missing body has a NULL `bts`. */
static tc_sem *arms_without_common_type(tc_check *cc, tc_expr *e, tc_sem *want, int hint, tc_sem **bts,
                                        const char *fits, const char *msg) {
    if (!want || hint) { diag(cc, e, TC_RULE_EXPR_NO_COMMON_TYPE, msg); return P(cc, TCS_ERROR); }
    for (int i = 0; i < e->ncases; i++) {
        if (!bts[i] || bts[i]->kind == TCS_ERROR || fits[i]) continue;
        tc_expr *body = e->cases[i].body;
        diag(cc, body, fit_code(cc, body, bts[i], want, TC_RULE_TYPE_MISMATCH), "arm not assignable to the expected type");
    }
    return want;
}

/* `TC_E_MATCH`: match-expr: LUB of arm bodies */
tc_sem *type_of_match(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *want = (tc_sem *)cc->join_expected; cc->join_expected = NULL;   /* the target, when the arms have one */
    int hint = cc->join_hint_node == (const void *)e;
    tc_sem *tgt = e->a ? type_of(cc, e->a) : P(cc, TCS_ANY);
    if (tuple_not_destructured(cc, e->a, tgt) || void_not_a_value(cc, e->a, tgt, "it cannot be matched")) tgt = P(cc, TCS_ERROR);
    tc_sem *acc = NULL;
    tc_expr *acc_lit = NULL;                                /* the last arm while every arm so far was a bare literal */
    tc_expr *acc_empty = NULL;                              /* the arm joined so far, while every arm was an untyped empty array */
    int acc_fits = 1;                                       /* every arm so far fits the target */
    int clash = 0;                                          /* two arms had no common type */
    tc_sem **bts = e->ncases ? tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * (size_t)e->ncases) : NULL;
    char *fits_arm = cov_alloc(cc, e->ncases);
    tc_scope *save = cc->scope;
    int tail = cc->tail_node == (const void *)e;
    for (int i = 0; i < e->ncases; i++) {
        bts[i] = NULL;
        if (!e->cases[i].body) continue;
        tc_scope *as = tc_scope_new(cc->scratch, save);
        bind_arm_patterns(cc, as, e->cases[i].pat, e->cases[i].alts, e->cases[i].nalts, e->a, tgt);
        cc->scope = as;
        if (e->cases[i].guard)                              /* a guard is a condition too */
            cond_operand_ok(cc, e->cases[i].guard, type_of(cc, e->cases[i].guard),
                            "a match guard", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);   /* `_ if a is Dog => …`:
                                                                  * the binder put the body on
                                                                  * the guard's true edge */
        if (tail) cc->tail_node = e->cases[i].body;
        tc_sem *bt = type_of(cc, e->cases[i].body);
        if (!tail && bt && bt->kind == TCS_TUPLE) tuple_kept(cc, e->cases[i].body);
        cc->scope = save;
        tc_expr *body = e->cases[i].body;
        int body_lit = is_int_literal(body) || is_float_literal(body);
        int fits = want ? assignable_ctx(cc, body, bt, want) : 0;
        bts[i] = bt; fits_arm[i] = (char)fits;
        if (acc) {
            tc_sem *lub = join_untyped_empty(cc, &acc_empty, acc, body, bt);   /* `[]` arms take the other arms' type */
            if (!lub) lub = join_types(cc, acc, bt);
            if (lub->kind == TCS_ERROR) {
                tc_sem *ad = num_literal_join(acc_lit, acc, body, bt);
                if (ad) { lub = ad; check_literal_range(cc, body, ad->kind); if (acc_lit) check_literal_range(cc, acc_lit, ad->kind); }
            }
            if (lub->kind == TCS_ERROR) { tc_sem *ci = join_nominals(cc, acc, bt); if (ci) lub = ci; }
            if (lub->kind == TCS_ERROR && want && acc_fits && fits) lub = want;   /* a target checks each arm instead of a common type */
            if (lub->kind == TCS_ERROR && acc->kind != TCS_ERROR && bt && bt->kind != TCS_ERROR) clash = 1;
            acc = lub;
            acc_lit = (acc_lit && body_lit) ? (is_float_literal(acc_lit) ? acc_lit : body) : NULL;   /* a float literal keeps the lead */
        } else { acc = bt; acc_lit = body_lit ? body : NULL; acc_empty = untyped_empty(body) ? body : NULL; }
        acc_fits = acc_fits && fits;
    }
    if (clash) acc = arms_without_common_type(cc, e, want, hint, bts, fits_arm, "match-expression arms have no common type");
    else e->empty_lit = untyped_empty(acc_empty);
    if (e->ncases == 0) diag(cc, e, TC_RULE_SYNTAX_INVALID_SOURCE, "a match needs at least one arm");
    else {
        tc_expr **pats = tc_arena_alloc(cc->scratch, sizeof(tc_expr *) * (size_t)e->ncases);
        tc_expr ***alts = tc_arena_alloc(cc->scratch, sizeof(tc_expr **) * (size_t)e->ncases);
        int *nalts = tc_arena_alloc(cc->scratch, sizeof(int) * (size_t)e->ncases);
        char *guarded = cov_alloc(cc, e->ncases);
        for (int i = 0; i < e->ncases; i++) {
            pats[i] = e->cases[i].pat; alts[i] = e->cases[i].alts; nalts[i] = e->cases[i].nalts;
            guarded[i] = e->cases[i].guard != NULL;
        }
        e->exhaustive = cov_check_arms(cc, tgt, e->ncases, pats, alts, nalts, guarded, TC_RULE_MATCH_UNREACHABLE_ARM);
        if (!e->exhaustive) diag(cc, e, TC_RULE_MATCH_NOT_EXHAUSTIVE, "match is not exhaustive");
    }
    r = acc ? acc : P(cc, TCS_VOID); return r;
    return r;
}

/* The arm rules both select forms share (spec 2.9.27): at least one arm (TCE09060), at most one
 * default `_` (TCE09059), and it is last (TCE09058); the expression form needs it (TCE09057), and so
 * does a select in a `when` body (TCE34014). A channel arm is typed here and its receive binding added,
 * immutable, to `as[i]`: a receive takes a channel, receiver or inbox (TCE09055), a send a channel or
 * sender (TCE09056) and a lightweight value (TCE34022) that fits the message type (TCE30001). */
static void check_select_arms(tc_check *cc, tc_expr **pats, int n, int is_expr, int in_when,
                              uint32_t line, uint32_t col, tc_scope **as) {
    int ndef = 0, first = -1;
    for (int i = 0; i < n; i++) {
        if (!pats[i] || pats[i]->kind != TC_E_WILDCARD) continue;
        if (ndef++) diag(cc, pats[i], TC_RULE_SELECT_DUPLICATE_DEFAULT, "a select has more than one default arm ('_')");
        else first = i;
    }
    if (n == 0) diag_at(cc, line, col, TC_RULE_SELECT_EMPTY, "a select has no arms");
    else if (ndef == 1 && first != n - 1) diag(cc, pats[first], TC_RULE_SELECT_DEFAULT_POSITION, "a select's default arm ('_') must be its last arm");
    if (n > 0 && !ndef && is_expr) diag_at(cc, line, col, TC_RULE_SELECT_MISSING_DEFAULT, "a select expression requires a trailing '_ => default' arm");
    if (n > 0 && !ndef && in_when) diag_at(cc, line, col, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: a 'select' without a default arm ('_') can wait");
    for (int i = 0; i < n; i++) {
        tc_expr *pat = pats[i];
        if (!pat || pat->kind != TC_E_BINARY || !pat->a || !pat->b) continue;
        if (pat->op == TC_TOK_SHL) {                                           /* recv: binding << endpoint */
            tc_mark_inbox_use(pat->b, 1);
            tc_sem *chs = type_of(cc, pat->b);
            if (chs && chs->kind != TCS_ANY && chs->kind != TCS_ERROR && chs->kind != TCS_NAMED &&
                !(chs->kind == TCS_NOMINAL && (chs->decl == &tc_b_channel || chs->decl == &tc_b_receiver || chs->decl == &tc_b_inbox)))
                diag(cc, pat->b, TC_RULE_SELECT_RECV_NOT_RECEIVER, "a select receive arm requires a channel, receiver or inbox");
            tc_sem *el = (chs && chs->kind == TCS_NOMINAL && chs->nmembers > 0) ? chs->members[0] : P(cc, TCS_ANY);
            if (pat->a->kind == TC_E_IDENT) {
                tc_sym *y = tc_scope_add(as[i], TC_SYM_VAR, pat->a->name, pat->a->namelen, NULL);
                y->type = el;
                y->is_iter = 1;                                                /* immutable, like a pattern binding (TCE192) */
            }
        } else if (pat->op == TC_OP_SHR) {                                     /* send: endpoint >> value */
            tc_sem *chs = type_of(cc, pat->a);
            int ends = chs && chs->kind == TCS_NOMINAL && (chs->decl == &tc_b_channel || chs->decl == &tc_b_sender) && chs->nmembers > 0;
            if (ends && joins_branches(pat->b) && !tc_sem_contains_named(chs->members[0])) cc->join_expected = chs->members[0];
            tc_sem *vt = type_of(cc, pat->b);
            cc->join_expected = NULL;
            if (chs && chs->kind == TCS_NOMINAL && chs->nmembers && tc_lightweight(cc, chs->members[0]) == 0)
                diag(cc, pat, TC_RULE_CHANNEL_NOT_LIGHTWEIGHT, "a channel message must be a lightweight value: a number, bool, enum or string, or a flat struct or variant of those; build anything else with 'with ch.send { ... }'");
            if (chs && chs->kind != TCS_ANY && chs->kind != TCS_ERROR && chs->kind != TCS_NAMED &&
                !(chs->kind == TCS_NOMINAL && (chs->decl == &tc_b_channel || chs->decl == &tc_b_sender)))
                diag(cc, pat->a, TC_RULE_SELECT_SEND_NOT_SENDER, "a select send arm requires a channel or sender");
            if (ends && vt && !assignable_ctx(cc, pat->b, vt, chs->members[0])) {
                diag(cc, pat->b, TC_RULE_TYPE_MISMATCH, "a select send arm's value does not fit the channel's message type");
                diag_explain(cc, vt, chs->members[0]);
            }
        }
    }
}

/* `TC_E_SELECT`: select-expr: LUB of arm bodies; recv arm binds `v` */
tc_sem *type_of_select(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *want = (tc_sem *)cc->join_expected; cc->join_expected = NULL;   /* the target, when the arms have one */
    int hint = cc->join_hint_node == (const void *)e;
    tc_sem *acc = NULL;
    tc_expr *acc_lit = NULL;                      /* the leading literal while every arm so far was a bare literal */
    tc_expr *acc_empty = NULL;                    /* the arm joined so far, while every arm was an untyped empty array */
    int acc_fits = 1;                             /* every arm so far fits the target */
    int clash = 0;                                /* two arms had no common type */
    tc_sem **bts = e->ncases ? tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * (size_t)e->ncases) : NULL;
    char *fits_arm = cov_alloc(cc, e->ncases);
    tc_scope *save = cc->scope;
    tc_expr **pats = e->ncases ? (tc_expr **)tc_arena_alloc(cc->scratch, sizeof(tc_expr *) * (size_t)e->ncases) : NULL;
    tc_scope **scopes = e->ncases ? (tc_scope **)tc_arena_alloc(cc->scratch, sizeof(tc_scope *) * (size_t)e->ncases) : NULL;
    for (int i = 0; i < e->ncases; i++) { pats[i] = e->cases[i].pat; scopes[i] = tc_scope_new(cc->scratch, save); }
    check_select_arms(cc, pats, e->ncases, 1, tc_in_when_body(cc), e->line, e->col, scopes);
    if (e->ncases == 0) return r;
    for (int i = 0; i < e->ncases; i++) {
        bts[i] = NULL;
        if (!e->cases[i].body) continue;
        tc_scope *as = scopes[i];
        cc->scope = as;
        tc_expr *body = e->cases[i].body;
        tc_sem *bt = type_of(cc, body);
        cc->scope = save;
        int body_lit = is_int_literal(body) || is_float_literal(body);
        int fits = want ? assignable_ctx(cc, body, bt, want) : 0;
        bts[i] = bt; fits_arm[i] = (char)fits;
        if (acc) {
            tc_sem *lub = join_untyped_empty(cc, &acc_empty, acc, body, bt);   /* `[]` arms take the other arms' type */
            if (!lub) lub = join_types(cc, acc, bt);
            if (lub->kind == TCS_ERROR) {
                tc_sem *ad = num_literal_join(acc_lit, acc, body, bt);
                if (ad) { lub = ad; check_literal_range(cc, body, ad->kind); if (acc_lit) check_literal_range(cc, acc_lit, ad->kind); }
            }
            if (lub->kind == TCS_ERROR) { tc_sem *ci = join_nominals(cc, acc, bt); if (ci) lub = ci; }
            if (lub->kind == TCS_ERROR && want && acc_fits && fits) lub = want;   /* a target checks each arm instead of a common type */
            if (lub->kind == TCS_ERROR && acc->kind != TCS_ERROR && bt->kind != TCS_ERROR) clash = 1;
            acc = lub;
            acc_lit = (acc_lit && body_lit) ? (is_float_literal(acc_lit) ? acc_lit : body) : NULL;
        } else { acc = bt; acc_lit = body_lit ? body : NULL; acc_empty = untyped_empty(body) ? body : NULL; }
        acc_fits = acc_fits && fits;
    }
    if (clash) acc = arms_without_common_type(cc, e, want, hint, bts, fits_arm, "select arms have no common type");
    else e->empty_lit = untyped_empty(acc_empty);
    r = acc ? acc : P(cc, TCS_VOID); return r;
    return r;
}

/* `TC_S_MATCH`: statement match: bind patterns, check arms */
void check_s_match(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    tc_sem *tgt = s->cond ? type_of(cc, s->cond) : P(cc, TCS_ANY);
    if (tuple_not_destructured(cc, s->cond, tgt) || void_not_a_value(cc, s->cond, tgt, "it cannot be matched")) tgt = P(cc, TCS_ERROR);
    if (s->nscases == 0) { diag_at(cc, s->line, s->col, TC_RULE_SYNTAX_INVALID_SOURCE, "a match needs at least one arm"); return; }
    tc_scope **scopes = tc_arena_alloc(cc->scratch, sizeof(tc_scope *) * (size_t)s->nscases);
    tc_expr **pats = tc_arena_alloc(cc->scratch, sizeof(tc_expr *) * (size_t)s->nscases);
    tc_expr ***alts = tc_arena_alloc(cc->scratch, sizeof(tc_expr **) * (size_t)s->nscases);
    int *nalts = tc_arena_alloc(cc->scratch, sizeof(int) * (size_t)s->nscases);
    char *guarded = cov_alloc(cc, s->nscases);
    for (int i = 0; i < s->nscases; i++) {
        tc_scase *cs = &s->scases[i];
        scopes[i] = tc_scope_new(cc->scratch, sc);
        bind_arm_patterns(cc, scopes[i], cs->pat, cs->alts, cs->nalts, s->cond, tgt);
        pats[i] = cs->pat; alts[i] = cs->alts; nalts[i] = cs->nalts; guarded[i] = cs->guard != NULL;
    }
    s->exhaustive = cov_check_arms(cc, tgt, s->nscases, pats, alts, nalts, guarded, TC_RULE_MATCH_UNREACHABLE_ARM);
    if (!s->exhaustive) diag_at(cc, s->line, s->col, TC_RULE_MATCH_STATEMENT_NOT_EXHAUSTIVE, "match statement is not exhaustive");
    for (int i = 0; i < s->nscases; i++) {
        tc_scase *cs = &s->scases[i];
        tc_scope *as = scopes[i];
        cc->scope = as;
        if (cs->guard)                               /* `_ if a is Dog { … }`: a guard is a condition */
            cond_operand_ok(cc, cs->guard, type_of(cc, cs->guard), "a match guard", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);
        if (cs->body_expr) type_of(cc, cs->body_expr);
        else if (cs->body_block) check_block(cc, cs->body_block, as, ret);
        cc->scope = sc;
    }
}

/* `TC_S_SELECT`: select arms: `v << ch` (recv, binds v), `ch >> val` (send), `_` (default) */
void check_s_select(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    tc_expr **pats = s->nscases ? (tc_expr **)tc_arena_alloc(cc->scratch, sizeof(tc_expr *) * (size_t)s->nscases) : NULL;
    tc_scope **scopes = s->nscases ? (tc_scope **)tc_arena_alloc(cc->scratch, sizeof(tc_scope *) * (size_t)s->nscases) : NULL;
    for (int i = 0; i < s->nscases; i++) { pats[i] = s->scases[i].pat; scopes[i] = tc_scope_new(cc->scratch, sc); }
    check_select_arms(cc, pats, s->nscases, 0, tc_scope_in_when_body(sc), s->line, s->col, scopes);
    for (int i = 0; i < s->nscases; i++) {
        tc_scase *cs = &s->scases[i];
        tc_scope *as = scopes[i];
        cc->scope = as;
        if (cs->body_expr) type_of(cc, cs->body_expr);
        else if (cs->body_block) check_block(cc, cs->body_block, as, ret);
        cc->scope = sc;
    }
}
