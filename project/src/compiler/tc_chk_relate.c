/**
 * tc_chk_relate.c - Questions about TYPES rather than about a program point, answered on demand from every phase:
 * assignability (both halves — the type-level rules and the contextual, expression-shape ones), the
 * integer / float literal fit rule, operator typing (arithmetic, bitwise, comparison, class operator
 * overloads, operator constraints) and generic-constraint satisfaction.
 */
#include "tc_chk.h"
#include <limits.h>

#define ACTX_FALLTHROUGH (-1)   /* "these rules do not decide" — try the next group */

/* forward declarations (module-local) */
static tc_method *nominal_operator_by_arity(tc_check *cc, tc_decl *d, const char *opn, int ol, int arity, int depth);
static int union_member_supports(tc_check *cc, tc_sem *m, const char *opn, int ol);

int is_enum_sem(tc_sem *s) {
    if (!s || s->kind != TCS_NOMINAL) return 0;
    const tc_decl *d = (const tc_decl *)s->decl;
    if (d == &tc_b_chanstatus || d == &tc_b_procstatus) return 1;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_ENUM;
}

int sem_opaque_kind(tc_sem *s) {
    if (!s || s->kind != TCS_NOMINAL) return 0;
    const tc_decl *d = (const tc_decl *)s->decl;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_OPAQUE) return 0;
    return d->aliased->is_ptr ? 2 : 1;
}

/* The declared backing type of an enum, read as a numeric operand; NULL for an enum without one
 * and for any other type. */
tc_sem *enum_backing(tc_check *cc, tc_sem *s) {
    const tc_decl *d = s && s->kind == TCS_NOMINAL ? (const tc_decl *)s->decl : NULL;
    if (!is_enum_sem(s) || !d->aliased) return NULL;
    switch (d->aliased->enc) {
        case TC_KW_INT:  return P(cc, TCS_INT);
        case TC_KW_UINT: return P(cc, TCS_UINT);
        case TC_KW_BYTE: return P(cc, TCS_BYTE);
        default:         return NULL;
    }
}

/* a bare integer literal (possibly negated) — adapts to the other operand's type */
int is_int_literal(tc_expr *x) {
    if (!x) return 0;
    if (x->kind == TC_E_UNARY && (x->op == TC_TOK_MINUS || x->op == TC_TOK_PLUS)) x = x->a;
    return x && x->kind == TC_E_INT && x->tok.num_suffix == 0;   /* only a *bare* literal adapts; `1i`/`1u` are pinned */
}

/* THE literal-fit rule: a bare integer literal fits any integer type, a suffixed one only its own.
 * `lit` may be a `+`/`-`-wrapped literal. */
int int_literal_fits(tc_expr *lit, tc_sem_kind k) {
    if (!lit) return 0;
    if (lit->kind == TC_E_UNARY && (lit->op == TC_TOK_MINUS || lit->op == TC_TOK_PLUS)) lit = lit->a;
    if (!lit || lit->kind != TC_E_INT) return 0;
    switch (lit->tok.num_suffix) {
        case 0:   return is_int(k);
        case 'u': return k == TCS_UINT;
        case 'i': return k == TCS_INT;
        default:  return 0;
    }
}

static tc_expr *int_literal_of(tc_expr *e) {
    if (e && e->kind == TC_E_UNARY && (e->op == TC_TOK_MINUS || e->op == TC_TOK_PLUS)) e = e->a;
    return e && e->kind == TC_E_INT ? e : NULL;
}

int int_literal_in_range(tc_expr *e, tc_sem_kind k) {
    tc_expr *lit = int_literal_of(e);
    uint64_t v;
    if (!lit || lit->tok.num_err || !tc_int_literal_value(lit->tok.start, &v)) return 1;
    int negative = e->kind == TC_E_UNARY && e->op == TC_TOK_MINUS;
    switch (k) {
        case TCS_INT:  return v <= (uint64_t)INT64_MAX + (negative ? 1u : 0u);
        case TCS_UINT: return !negative || v == 0;
        case TCS_BYTE: return negative ? v == 0 : v <= 255;
        default: return 1;
    }
}

void check_literal_range(tc_check *cc, tc_expr *e, tc_sem_kind k) {
    tc_expr *lit = int_literal_of(e);
    if (!lit || lit->tok.num_err) return;
    lit->lit_ok = 1;
    if (!int_literal_in_range(e, k)) diag(cc, e, TC_RULE_LITERAL_OUT_OF_RANGE, "the literal's value does not fit '%s'", k == TCS_INT ? "int" : k == TCS_UINT ? "uint" : "byte");
}

/* A value above int's maximum needs a context that takes it; whether one does is known at the end of the body. */
void check_int_literal(tc_check *cc, tc_expr *e) {
    uint64_t v;
    if (e->tok.num_err) return;
    if (!tc_int_literal_value(e->tok.start, &v)) {
        diag(cc, e, TC_RULE_LITERAL_OUT_OF_RANGE, "the literal needs more than 64 bits");
        return;
    }
    if (v <= INT64_MAX || e->tok.num_suffix == 'u' || e->lit_ok) return;
    tc_big_lit big = { e, cc->cur_decl };
    if (cc->nbig_lits == cc->big_lit_cap) {
        cc->big_lit_cap = cc->big_lit_cap ? cc->big_lit_cap * 2 : 8;
        cc->big_lits = realloc(cc->big_lits, sizeof(tc_big_lit) * (size_t)cc->big_lit_cap);
        if (!cc->big_lits) abort();
    }
    cc->big_lits[cc->nbig_lits++] = big;
}

void check_big_int_literals(tc_check *cc) {
    void *saved_decl = cc->cur_decl;
    for (int i = 0; i < cc->nbig_lits; i++)
        if (!cc->big_lits[i].lit->lit_ok) {
            cc->cur_decl = cc->big_lits[i].decl;
            check_literal_range(cc, cc->big_lits[i].lit, TCS_INT);
        }
    cc->cur_decl = saved_decl;
    free(cc->big_lits);
    cc->big_lits = NULL;
    cc->nbig_lits = cc->big_lit_cap = 0;
}

/* Channel and inbox capacities share the uint parameter contract. */
void check_channel_capacity(tc_check *cc, tc_expr *cap) {
    if (!cap) return;
    tc_sem *actual = type_of(cc, cap);
    if (!assignable_ctx(cc, cap, actual, P(cc, TCS_UINT))) {
        diag(cc, cap, TC_RULE_TYPE_MISMATCH, "channel capacity must be a uint");
        return;
    }
}

int is_float_literal(tc_expr *x) {
    if (!x) return 0;
    if (x->kind == TC_E_UNARY && (x->op == TC_TOK_MINUS || x->op == TC_TOK_PLUS)) x = x->a;
    return x && (x->kind == TC_E_FLOAT || x->kind == TC_E_DOUBLE) && x->tok.num_suffix == 0;  /* `1.0` adapts; `1.0f` is pinned */
}

int same_type_ctx(tc_check *cc, tc_sem *a, tc_sem *b) {
    if (a == b) return 1;
    if (!a || !b || a->kind == TCS_ERROR || b->kind == TCS_ERROR || a->kind == TCS_ANY || b->kind == TCS_ANY) return 0;
    return prove_type_ctx(cc, a, b, TC_REL_IDENTITY) && prove_type_ctx(cc, b, a, TC_REL_IDENTITY);
}

static void fn_value_returns(tc_check *cc, tc_stmt *s, tc_sem *want) {
    if (!s) return;
    if (s->kind == TC_S_RETURN) { fn_value_context(cc, s->expr, want); return; }
    for (int i = 0; i < s->nstmts; i++) fn_value_returns(cc, s->stmts[i], want);
    fn_value_returns(cc, s->then_s, want); fn_value_returns(cc, s->else_s, want); fn_value_returns(cc, s->init, want);
    for (int i = 0; i < s->nscases; i++) fn_value_returns(cc, s->scases[i].body_block, want);
}

void fn_value_context(tc_check *cc, tc_expr *e, tc_sem *want) {
    if (!e || !want) return;
    if (want->kind == TCS_NULLABLE) want = want->elem;
    switch (e->kind) {
        case TC_E_IDENT: case TC_E_MEMBER:
            if (want->kind == TCS_FUNCTION) e->fn_want = want;
            break;
        case TC_E_IF: fn_value_context(cc, e->b, want); fn_value_context(cc, e->c, want); break;
        case TC_E_MATCH: case TC_E_SELECT:
            for (int i = 0; i < e->ncases; i++) fn_value_context(cc, e->cases[i].body, want);
            break;
        case TC_E_LETIN: fn_value_context(cc, e->a, want); break;
        case TC_E_DO: fn_value_returns(cc, e->block, want); break;
        case TC_E_ARRAY:
            if (want->kind != TCS_ARRAY) break;
            for (int i = 0; i < e->nlist; i++)
                if (!(e->list[i]->kind == TC_E_UNARY && e->list[i]->op == TC_TOK_ELLIPSIS)) fn_value_context(cc, e->list[i], want->elem);
            break;
        case TC_E_STRUCT: {
            tc_sem *st = want->kind == TCS_STRUCT ? want : sem_is_value_struct(want) ? tc_lower_struct_instance(cc->sem, want) : NULL;
            if (!st || st->kind != TCS_STRUCT || !e->fnames) break;
            for (int i = 0; i < e->nlist; i++) {
                if (!e->fnames[i] || (e->fspread && e->fspread[i])) continue;
                for (int k = 0; k < st->nmembers; k++)
                    if (st->fnamelens[k] == e->fnamelens[i] && memcmp(st->fnames[k], e->fnames[i], (size_t)e->fnamelens[i]) == 0)
                        { fn_value_context(cc, e->list[i], st->members[k]); break; }
            }
            break;
        }
        default: break;
    }
}

tc_sem *fn_value_want(tc_check *cc, const tc_expr *e) {
    tc_sem *want = cc->expect_node == (const void *)e ? (tc_sem *)cc->expect_type
                 : cc->fnval_node == (const void *)e ? (tc_sem *)cc->fnval_expected : NULL;
    if (!want) want = (tc_sem *)e->fn_want;
    if (want && want->kind == TCS_NULLABLE) want = want->elem;
    return want;
}

int joins_branches(const tc_expr *e) {
    while (e && e->kind == TC_E_LETIN) e = e->a;
    return e && (e->kind == TC_E_IF || e->kind == TC_E_MATCH || e->kind == TC_E_SELECT ||
                 e->kind == TC_E_DO || e->kind == TC_E_ARRAY);
}
int join_unknown(tc_check *cc, tc_sem *t) {
    return !t || t->kind == TCS_ANY || t->kind == TCS_ERROR || (t->kind == TCS_NAMED && !scope_param_in(cc, t, 0));
}
int is_empty_array_literal(const tc_expr *e) { return e && e->kind == TC_E_ARRAY && e->nlist == 0; }

/* Spec 3.4.4: the empty array literal `e` has its value from, when it has no type of its own: `[]`
 * itself, or a construct whose joined values all are such. NULL for any other value. */
tc_expr *untyped_empty(const tc_expr *e) {
    if (!e) return NULL;
    return is_empty_array_literal(e) ? (tc_expr *)e : e->empty_lit;
}

/* Spec 3.4.4: `x` is used where nothing gives a type: joined values that are all untyped empty arrays are an error.
 * Returns nonzero when it reported one: the value then has no type. */
int untyped_empty_use(tc_check *cc, const tc_expr *x) {
    if (!x) return 0;
    int n = 0;
    if (untyped_empty(x)) {
        diag(cc, untyped_empty(x), TC_RULE_LITERAL_UNTYPED_EMPTY_ARRAY, is_empty_array_literal(x)
             ? "an empty array literal needs a type context (annotate or cast)"
             : "an empty array literal has no type here: no other value of this result gives it one");
        n = 1;
    } else if (x->kind == TC_E_STRUCT || x->kind == TC_E_TUPLE)  /* a fresh aggregate: its fields and members */
        for (int i = 0; i < x->nlist; i++) n |= untyped_empty_use(cc, x->list[i]);
    return n;
}

/* Spec 3.4.4: an untyped empty array among joined values takes its type from the others, whichever is
 * written first. `a` is the type joined so far and `*ua` the value it stands for while every value so
 * far was untyped (NULL otherwise); `eb` of type `b` is the next value. Returns the joined type, the
 * error type when the untyped value does not fit the others, or NULL when neither value is untyped. */
tc_sem *join_untyped_empty(tc_check *cc, tc_expr **ua, tc_sem *a, tc_expr *eb, tc_sem *b) {
    tc_expr *ea = *ua, *ub = untyped_empty(eb) ? eb : NULL;
    if (!ea && !ub) return NULL;
    if (!a || !b || join_unknown(cc, a) || join_unknown(cc, b)) { *ua = NULL; return NULL; }
    if (b->kind == TCS_NEVER) return ea ? a : NULL;                        /* a path that gives no value */
    if (a->kind == TCS_NEVER) { *ua = ub; return b; }
    if (b->kind == TCS_NULL) return ea ? (a->kind == TCS_NULLABLE ? a : tc_sem_nullable(cc->sem, a)) : NULL;
    if (a->kind == TCS_NULL) { *ua = ub; return b->kind == TCS_NULLABLE ? b : tc_sem_nullable(cc->sem, b); }
    tc_sem *err = tc_sem_prim(cc->sem, TCS_ERROR);
    if (ea && ub) {
        if (assignable_ctx(cc, ub, b, a)) return a;
        *ua = ub;
        if (assignable_ctx(cc, ea, a, b)) return b;
        *ua = NULL;
        return err;
    }
    tc_expr *ue = ea ? ea : ub;
    tc_sem *from = ea ? a : b, *to = ea ? b : a;
    if (from->kind == TCS_NULLABLE && to->kind != TCS_NULLABLE) to = tc_sem_nullable(cc->sem, to);
    *ua = NULL;
    tc_sem *arr = to->kind == TCS_NULLABLE ? to->elem : to;
    return arr->kind == TCS_ARRAY && assignable_ctx(cc, ue, from, to) ? to : err;
}

/* Two values with no common type may still join when one is a bare literal adapting to the
 * other's numeric type (`if c => 0 else x` with `x: f64` is f64). NULL when neither adapts. */
tc_sem *num_literal_join(tc_expr *ea, tc_sem *a, tc_expr *eb, tc_sem *b) {
    if (is_int_literal(ea) && is_num(b->kind)) return b;
    if (is_int_literal(eb) && is_num(a->kind)) return a;
    if (int_literal_fits(ea, b->kind)) return b;              /* `0xFFu` fits a byte as well as a uint */
    if (int_literal_fits(eb, a->kind)) return a;
    if (is_float_literal(ea) && (b->kind == TCS_F32 || b->kind == TCS_F64)) return b;
    if (is_float_literal(eb) && (a->kind == TCS_F32 || a->kind == TCS_F64)) return a;
    return NULL;
}

/* The declared result of the operator method `op` (by arity) on a bound type argument that is a class,
 * an interface or a prototype'd struct, `Self` read as the operand itself; NULL for any other type or
 * when no such method exists (`opcon_satisfied` reports that). */
/* The operator method `op` of a bound type argument, picked by arity and (binary) by the right operand
 * `rr` as a call would pick it, with its signature substituted for the instance: *sig_out gets the
 * signature, the method is returned; NULL when the type has no such operator. */
static tc_method *bound_operator_pick(tc_check *cc, tc_sem *t, tc_token_kind op, int arity, tc_sem *rr, tc_sem **sig_out) {
    int len; const char *nm = tc_op_method_name(op, &len);
    if (!nm) { if (op == TC_TOK_TILDE) { nm = "~"; len = 1; } else return NULL; }
    *sig_out = NULL;
    if (!t || t->kind != TCS_NOMINAL || !t->decl) return NULL;
    if (!nominal_operator_by_arity(cc, (tc_decl *)t->decl, nm, len, arity, 0)) return NULL;
    tc_sem *args[1] = { rr }; tc_sem *sig = NULL; int outcome = TC_OVL_NONE;
    tc_expr **saved_args = cc->ovl_args;
    cc->ovl_args = NULL;
    tc_method *me = resolve_method_overload(cc, t, nm, len, args, arity && rr ? 1 : 0, 1, &sig, &outcome);   /* by arity, and by the right operand */
    cc->ovl_args = saved_args;
    if (me && sig && sig->kind == TCS_FUNCTION && sig->nmembers == arity) { *sig_out = sig; return me; }
    return nominal_operator_by_arity(cc, (tc_decl *)t->decl, nm, len, arity, 0);
}

static tc_sem *bound_operator_result(tc_check *cc, tc_sem *t, tc_token_kind op, int arity, tc_sem *rr) {
    if (!t) return NULL;
    if (t->kind == TCS_NOMINAL && t->decl) {
        tc_sem *sig = NULL;
        tc_method *me = bound_operator_pick(cc, t, op, arity, rr, &sig);
        if (!me) return NULL;
        int sd = method_ret_self_depth(me);
        if (sd) return self_result_as(cc, t, sd);
        if (sig) return sig->elem;
        return me->ret ? tc_lower_type_scoped(cc->sem, cc->scope, me->ret) : tc_sem_prim(cc->sem, TCS_ANY);
    }
    if (t->kind == TCS_STRUCT && t->name && t->namelen) {
        int len; const char *nm = tc_op_method_name(op, &len);
        if (!nm) { if (op == TC_TOK_TILDE) { nm = "~"; len = 1; } else return NULL; }
        tc_sem *m = proto_method_arity(cc, t, nm, len, arity);
        return (m && m->kind == TCS_FUNCTION) ? m->elem : NULL;
    }
    return NULL;
}

/* Evaluate an operator-constraint expression (`-T`, `(A > B)`, `T + T`, …) under
 * generic bindings `b` — used to infer a result param `R` in `<… || expr -> R>`.
 * Standalone (no memoization) since the same expr node serves every instantiation. */
tc_sem *eval_opcon(tc_check *cc, tc_expr *e, tc_gbind *b, int nb) {
    if (!e) return tc_sem_prim(cc->sem, TCS_ANY);
    switch (e->kind) {
        case TC_E_IDENT: {
            for (int i = 0; i < nb; i++)
                if (b[i].len == e->namelen && memcmp(b[i].name, e->name, (size_t)e->namelen) == 0)
                    return b[i].type ? b[i].type : tc_sem_prim(cc->sem, TCS_ANY);
            tc_sem_kind pk;                                       /* a concrete type name, e.g. `int` in `(T + int)` */
            if (prim_ctor_kind(e->name, e->namelen, &pk)) return tc_sem_prim(cc->sem, pk);
            return tc_sem_prim(cc->sem, TCS_ANY);
        }
        case TC_E_UNARY: {
            if (e->op == TC_TOK_BANG) return tc_sem_prim(cc->sem, TCS_BOOL);   /* `!x` → bool */
            if (e->op == TC_TOK_HASH) return tc_sem_prim(cc->sem, TCS_STRING);   /* `#x` → string */
            tc_sem *l = eval_opcon(cc, e->a, b, nb);
            tc_sem *m = bound_operator_result(cc, l, e->op, 0, NULL);  /* a class or prototype operator: its declared result */
            return m ? m : l;                                    /* `-T`/`~T` on a number → operand type */
        }
        case TC_E_BINARY: {
            tc_token_kind op = e->op;
            if (op == TC_TOK_LT || op == TC_TOK_GT || op == TC_TOK_LE || op == TC_TOK_GE ||
                op == TC_TOK_EQ || op == TC_TOK_NE || op == TC_TOK_ANDAND || op == TC_TOK_OROR)
                return tc_sem_prim(cc->sem, TCS_BOOL);
            tc_sem *l = eval_opcon(cc, e->a, b, nb), *rr = eval_opcon(cc, e->b, b, nb);
            { tc_sem *m = bound_operator_result(cc, l, op, 1, rr); if (m) return m; }   /* a class or prototype operator: its declared result */
            if (op == TC_TOK_PLUS && (l->kind == TCS_STRING || rr->kind == TCS_STRING))
                return tc_sem_prim(cc->sem, TCS_STRING);             /* string concatenation */
            return tc_sem_common(cc->sem, l, rr);                /* two numerics: identical or no result */
        }
        default: return tc_sem_prim(cc->sem, TCS_ANY);
    }
}

/* Does an operator-constraint expression combine two different numeric types under these bindings
 * (`(A + B)` with A = int, B = f64)? Such an operation has no result: numbers never mix. */
int opcon_mixed_numeric(tc_check *cc, tc_expr *e, tc_gbind *b, int nb) {
    if (!e) return 0;
    if (e->kind == TC_E_UNARY) return opcon_mixed_numeric(cc, e->a, b, nb);
    if (e->kind != TC_E_BINARY) return 0;
    if (opcon_mixed_numeric(cc, e->a, b, nb) || opcon_mixed_numeric(cc, e->b, b, nb)) return 1;
    tc_sem *l = eval_opcon(cc, e->a, b, nb), *rr = eval_opcon(cc, e->b, b, nb);
    return is_num(l->kind) && is_num(rr->kind) && l != rr;
}

/* The result of operator method `opn` as a generic's TYPE constraint declares it, or NULL when the
 * constraint has no such operator: an inline `interface { fn +(T) -> T }` (its methods by name, the
 * declared result lowered in the current scope so `T` stays the generic), a named interface / class
 * (a member lookup on the lowered type), or any member of a join / union that carries it. */
/* The operator method `opn` with exactly `arity` parameters on a class or interface declaration, its
 * super interfaces and its reused impls, or NULL. `+` and `-` are two operators told apart by arity
 * (spec 2.9.13), so a lookup for one never settles for the other. */
static tc_method *nominal_operator_by_arity(tc_check *cc, tc_decl *d, const char *opn, int ol, int arity, int depth) {
    if (!d || depth > 8 || d->kind != TC_D_TYPE || !d->aliased) return NULL;
    tc_type *b = d->aliased;
    if (b->kind != TC_T_CLASS && b->kind != TC_T_INTERFACE && b->kind != TC_T_IMPL) return NULL;
    for (int i = 0; i < b->nmethods; i++)
        if (tc_method_answers_to(&b->methods[i], opn, ol) && b->methods[i].nparams == arity) return &b->methods[i];
    for (int i = 0; i < b->nsupers; i++) {
        tc_sem *ss = lower_decl_type(cc, d, b->supers[i]);
        if (!ss || ss->kind != TCS_NOMINAL || !ss->decl) continue;
        tc_method *me = nominal_operator_by_arity(cc, (tc_decl *)ss->decl, opn, ol, arity, depth + 1);
        if (me) return me;
    }
    return NULL;
}

static tc_sem *constraint_op_result(tc_check *cc, tc_type *ct, const char *opn, int ol, int arity, tc_method **me_out) {
    if (!ct) return NULL;
    if (ct->kind == TC_T_INTERFACE) {
        for (int i = 0; i < ct->nmethods; i++)
            if (tc_method_answers_to(&ct->methods[i], opn, ol) && ct->methods[i].nparams == arity) {
                if (me_out) *me_out = &ct->methods[i];
                return ct->methods[i].ret ? tc_lower_type_scoped(cc->sem, cc->scope, ct->methods[i].ret) : P(cc, TCS_ANY);
            }
        for (int i = 0; i < ct->nsupers; i++) { tc_sem *r = constraint_op_result(cc, ct->supers[i], opn, ol, arity, me_out); if (r) return r; }
        return NULL;
    }
    if (ct->kind == TC_T_JOIN) {
        for (int i = 0; i < ct->nlist; i++) { tc_sem *r = constraint_op_result(cc, ct->list[i], opn, ol, arity, me_out); if (r) return r; }
        return NULL;
    }
    if (ct->kind == TC_T_UNION) {                         /* every member must support it; the result is the parameter itself */
        if (arity != 1 || ct->nlist == 0) return NULL;
        for (int i = 0; i < ct->nlist; i++) {
            tc_sem *m = tc_lower_type_scoped(cc->sem, cc->scope, ct->list[i]);
            if (!union_member_supports(cc, m, opn, ol)) return NULL;
        }
        return P(cc, TCS_ANY);
    }
    tc_sem *cs = tc_lower_type_scoped(cc->sem, cc->scope, ct);
    if (cs && cs->kind == TCS_UNION)                      /* `type Num = int | f64` names the same union */
        return arity == 1 && union_member_supports(cc, cs, opn, ol) ? P(cc, TCS_ANY) : NULL;
    if (!cs || cs->kind == TCS_ANY || cs->kind == TCS_NAMED || cs->kind == TCS_ERROR) return NULL;
    if (cs->kind == TCS_NOMINAL) {
        tc_method *me = nominal_operator_by_arity(cc, (tc_decl *)cs->decl, opn, ol, arity, 0);
        if (!me) return NULL;
        if (me_out) *me_out = me;
        tc_sem *m = member_type(cc, NULL, cs, opn, ol);              /* the substituted signature of that name */
        if (m && m->kind == TCS_FUNCTION && m->nmembers == arity) return m->elem;
        return me->ret ? tc_lower_type_scoped(cc->sem, cc->scope, me->ret) : P(cc, TCS_ANY);
    }
    if (cs->kind == TCS_STRUCT && cs->name && cs->namelen) {
        tc_sem *m = proto_method_arity(cc, cs, opn, ol, arity);
        return (m && m->kind == TCS_FUNCTION) ? m->elem : NULL;
    }
    return NULL;
}

/* Is `name` a type parameter in scope: the enclosing function's, the method's own or the class's? */
static int scope_generic(tc_check *cc, const char *name, int len) {
    tc_decl *fd = (tc_decl *)cc->cur_decl;
    for (int g = 0; fd && g < fd->ngenerics; g++) if (name_eq(fd->generics[g].name, fd->generics[g].namelen, name, len)) return 1;
    tc_method *me = (tc_method *)cc->cur_method;
    for (int g = 0; me && g < me->ngenerics; g++) if (name_eq(me->generics[g].name, me->generics[g].namelen, name, len)) return 1;
    tc_sem *th = (tc_sem *)cc->this_type;
    tc_decl *cd = th && th->kind == TCS_NOMINAL ? (tc_decl *)th->decl : NULL;
    for (int g = 0; cd && g < cd->ngenerics; g++) if (name_eq(cd->generics[g].name, cd->generics[g].namelen, name, len)) return 1;
    return 0;
}

/* does an operator-constraint operand pattern (`T`, `int`) match an operand's type? A method's
 * constraint may name the class's parameter (`<U || (U + T) -> U>`), so any parameter in scope counts. */
static int opnd_matches(tc_check *cc, tc_decl *fd, tc_expr *pat, tc_sem *t) {
    (void)fd;
    if (!pat || pat->kind != TC_E_IDENT) return 0;
    if (scope_generic(cc, pat->name, pat->namelen))
        return t->kind == TCS_NAMED && name_eq(t->name, t->namelen, pat->name, pat->namelen);
    tc_sem_kind pk;
    return prim_ctor_kind(pat->name, pat->namelen, &pk) && t->kind == pk;
}

/* Does a method declare its result as `Self` (1) or `Self?` (2)? Through a bound that is the type
 * parameter itself, or its nullable. 0 otherwise. */
int method_ret_self_depth(const tc_method *me) {
    const tc_type *r = me ? me->ret : NULL;
    int nul = 0;
    if (r && r->kind == TC_T_NULLABLE && r->of) { r = r->of; nul = 1; }
    if (r && r->kind == TC_T_NAME && r->namelen == 4 && memcmp(r->name, "Self", 4) == 0 && r->ngargs == 0) return nul ? 2 : 1;
    return 0;
}

/* The type parameter `a` (a NAMED sem) as a method's `Self` result gives it: `a` or `a?`. */
tc_sem *self_result_as(tc_check *cc, tc_sem *a, int depth) {
    return depth == 2 ? tc_sem_nullable(cc->sem, a) : a;
}

/* Does `t` mention a type parameter of the function, method or class being checked? An unresolved
 * name is also NAMED but is reported on its own, not held to the parameter rules. */
typedef struct {
    tc_sem **seen, *local_seen[32];
    tc_sem **stack, *local_stack[32];
    size_t capacity, count, stack_capacity, nstack;
} named_scan;

static size_t named_scan_hash(tc_sem *type) {
    uintptr_t key = (uintptr_t)type >> 3;
    return (size_t)((key ^ (key >> 17)) * (uintptr_t)0x9e3779b1u);
}

static int named_scan_seen(named_scan *scan, tc_sem *type) {
    if (scan->count >= scan->capacity / 2) {
        if (scan->capacity > SIZE_MAX / 2 / sizeof(*scan->seen)) abort();
        size_t capacity = scan->capacity * 2;
        tc_sem **seen = calloc(capacity, sizeof(*seen));
        if (!seen) abort();
        for (size_t i = 0; i < scan->capacity; i++) if (scan->seen[i]) {
            size_t slot = named_scan_hash(scan->seen[i]) & (capacity - 1);
            while (seen[slot]) slot = (slot + 1) & (capacity - 1);
            seen[slot] = scan->seen[i];
        }
        if (scan->seen != scan->local_seen) free(scan->seen);
        scan->seen = seen;
        scan->capacity = capacity;
    }
    size_t slot = named_scan_hash(type) & (scan->capacity - 1);
    while (scan->seen[slot] && scan->seen[slot] != type) slot = (slot + 1) & (scan->capacity - 1);
    if (scan->seen[slot]) return 1;
    scan->seen[slot] = type;
    scan->count++;
    return 0;
}

static void named_scan_push(named_scan *scan, tc_sem *type) {
    if (!type) return;
    if (scan->nstack == scan->stack_capacity) {
        if (scan->stack_capacity > SIZE_MAX / 2 / sizeof(*scan->stack)) abort();
        size_t capacity = scan->stack_capacity * 2;
        tc_sem **stack = malloc(capacity * sizeof(*stack));
        if (!stack) abort();
        memcpy(stack, scan->stack, scan->nstack * sizeof(*stack));
        if (scan->stack != scan->local_stack) free(scan->stack);
        scan->stack = stack;
        scan->stack_capacity = capacity;
    }
    scan->stack[scan->nstack++] = type;
}

/* Discovery visits each semantic node once, including guard-only generic claims. */
typedef enum { FIND_PARAM, FIND_SCOPED_PARAM, FIND_DEFERRED } type_search;

static tc_sem *find_component(tc_check *cc, tc_sem *type, type_search search, const char *name, int len,
                              int structural, const tc_bound_path *path) {
    int scoped = search == FIND_SCOPED_PARAM;
    if (!type || (structural && type->kind == TCS_NAMED) || (scoped && (!cc || !cc->scope))) return NULL;
    named_scan scan = {0};
    scan.seen = scan.local_seen;
    scan.stack = scan.local_stack;
    scan.capacity = scan.stack_capacity = 32;
    named_scan_push(&scan, type);
    tc_sem *found = NULL;
    while (scan.nstack) {
        tc_sem *t = scan.stack[--scan.nstack];
        if (named_scan_seen(&scan, t)) continue;
        if (search == FIND_DEFERRED ? tc_sem_is_deferred(t) : t->kind == TCS_NAMED) {
            if (name && !name_eq(t->name, t->namelen, name, len)) continue;
            if (scoped) {
                tc_sym *symbol = tc_scope_lookup(cc->scope, t->name, t->namelen);
                if (!symbol || symbol->kind != TC_SYM_GENERIC) continue;
                const tc_bound_path *p = path;
                while (p && !name_eq(p->param->name, p->param->namelen, t->name, t->namelen)) p = p->prev;
                if (p) continue;
            }
            found = t;
            break;
        }
        if (t->kind == TCS_ARRAY || t->kind == TCS_NULLABLE) named_scan_push(&scan, t->elem);
        else if (t->kind == TCS_STRUCT || t->kind == TCS_TUPLE || t->kind == TCS_NOMINAL ||
                 t->kind == TCS_FUNCTION || t->kind == TCS_UNION || t->kind == TCS_JOIN) {
            if (t->kind == TCS_FUNCTION) named_scan_push(&scan, tc_sem_guard_type(t));
            for (int i = t->nmembers; i-- > 0;) named_scan_push(&scan, t->members[i]);
            if (t->kind == TCS_FUNCTION) named_scan_push(&scan, t->elem);
        }
    }
    if (scan.seen != scan.local_seen) free(scan.seen);
    if (scan.stack != scan.local_stack) free(scan.stack);
    return found;
}

int result_has_deferred_type(tc_sem *t) {
    if (!t || t->kind < TCS_PRIM_COUNT) return tc_sem_is_deferred(t);
    return find_component(NULL, t, FIND_DEFERRED, NULL, 0, 0, NULL) != NULL;
}

tc_sem *scope_param_in(tc_check *cc, tc_sem *t, const tc_bound_path *path) {
    return find_component(cc, t, FIND_SCOPED_PARAM, NULL, 0, 0, path);
}

int names_scope_param(tc_check *cc, tc_sem *t, int depth) {
    (void)depth;
    return scope_param_in(cc, t, NULL) != NULL;
}

/* The type an operator constraint declares for its result: `-> R` (a type parameter), `-> string`,
 * or `any` when it names none. */
static tc_sem *opcon_result_sem(tc_check *cc, tc_decl *fd, tc_opcon *o) {
    if (!o->result) return P(cc, TCS_ANY);               /* granted, unnamed result */
    for (int g = 0; g < fd->ngenerics; g++)
        if (name_eq(fd->generics[g].name, fd->generics[g].namelen, o->result, o->resultlen))
            return tc_sem_named(cc->sem, o->result, o->resultlen);
    tc_sem_kind pk;
    return prim_ctor_kind(o->result, o->resultlen, &pk) ? P(cc, pk) : tc_sem_named(cc->sem, o->result, o->resultlen);
}

/* The type parameter a NAMED operand names, with its bound: the enclosing function's (`cur_decl`), the
 * class's (`this_type`) or the method's own (`cur_method`). Returns 1 and the bound, or 0. */
static int operand_generic(tc_check *cc, tc_sem *t, tc_type **bound, tc_decl **owner, tc_decl *scratch) {
    if (!t || t->kind != TCS_NAMED) return 0;
    *owner = NULL;
    tc_decl *fd = (tc_decl *)cc->cur_decl;
    for (int g = 0; fd && g < fd->ngenerics; g++)
        if (name_eq(fd->generics[g].name, fd->generics[g].namelen, t->name, t->namelen)) { *bound = fd->generics[g].constraint; *owner = fd; return 1; }
    tc_method *me = (tc_method *)cc->cur_method;
    for (int g = 0; me && g < me->ngenerics; g++)
        if (name_eq(me->generics[g].name, me->generics[g].namelen, t->name, t->namelen)) {
            *bound = me->generics[g].constraint;
            memset(scratch, 0, sizeof *scratch);           /* the method's generics and constraints, seen as a declaration */
            scratch->generics = me->generics; scratch->ngenerics = me->ngenerics;
            scratch->opcons = me->opcons; scratch->nopcons = me->nopcons;
            *owner = scratch;
            return 1;
        }
    tc_sem *th = (tc_sem *)cc->this_type;
    tc_decl *cd = th && th->kind == TCS_NOMINAL ? (tc_decl *)th->decl : NULL;
    for (int g = 0; cd && g < cd->ngenerics; g++)
        if (name_eq(cd->generics[g].name, cd->generics[g].namelen, t->name, t->namelen)) { *bound = cd->generics[g].constraint; *owner = cd; return 1; }
    return 0;
}

/* `-x`, `~x` on a type parameter: the result an operator constraint of that shape declares
 * (`<T || -T -> string>` makes `-x` a string). NULL when no constraint names the operator. */
tc_sem *generic_unary_operator(tc_check *cc, tc_expr *e, tc_sem *a) {
    tc_type *bound = NULL; tc_decl *fd = NULL; tc_decl scratch;
    if (!operand_generic(cc, a, &bound, &fd, &scratch) || !fd) return NULL;   /* the owning fn, method or class carries the constraints */
    for (int i = 0; i < fd->nopcons; i++) {
        tc_opcon *o = &fd->opcons[i];
        tc_expr *x = o->expr;
        if (!x || x->kind != TC_E_UNARY || x->op != e->op) continue;
        if (!opnd_matches(cc, fd, x->a, a)) continue;
        return opcon_result_sem(cc, fd, o);
    }
    return NULL;
}


/* Does a lowered union member support the binary operator `opn` between two values of ITS OWN type?
 * A number supports arithmetic, an integer (or an enum over one) the bitwise and shift operators
 * too, a string `+`; a class, interface or prototype'd struct its one-parameter method when that
 * parameter takes the member itself; a nested union when all of its members do (spec 2.6.4: a
 * union bound licenses an operator only when every member supports it). */
static int union_member_supports(tc_check *cc, tc_sem *m, const char *opn, int ol) {
    if (!m) return 0;
    if (m->kind == TCS_UNION) {
        for (int i = 0; i < m->nmembers; i++) if (!union_member_supports(cc, m->members[i], opn, ol)) return 0;
        return m->nmembers > 0;
    }
    { tc_sem *eb = enum_backing(cc, m); if (eb) m = eb; }
    if (is_enum_sem(m)) return ol == 2 ? (opn[0] == '=' || opn[0] == '!' || opn[1] == '=') : (opn[0] == '<' || opn[0] == '>');
    if (m->kind == TCS_NOMINAL || m->kind == TCS_STRUCT) {
        tc_sem *f;
        if (m->kind == TCS_NOMINAL) {
            if (!nominal_operator_by_arity(cc, (tc_decl *)m->decl, opn, ol, 1, 0)) return 0;
            f = member_type(cc, NULL, m, opn, ol);
        } else {
            if (!m->name || !m->namelen) return 0;
            f = proto_method_arity(cc, m, opn, ol, 1);
            if (!f || f->kind != TCS_FUNCTION) return 0;
        }
        if (!f || f->kind != TCS_FUNCTION || f->nmembers != 1 || !f->members[0]) return m->kind == TCS_NOMINAL;
        return tc_sem_assignable(cc->sem, m, f->members[0]);
    }
    int arith = ol == 1 && strchr("+-*/%", opn[0]) != NULL;
    int bits  = (ol == 1 && strchr("&|^~", opn[0]) != NULL) || (ol == 2 && (opn[0] == '<' || opn[0] == '>') && opn[1] == opn[0]);
    int order = (ol == 1 && (opn[0] == '<' || opn[0] == '>')) || (ol == 2 && (opn[0] == '<' || opn[0] == '>') && opn[1] == '=');
    int equal = ol == 2 && (opn[0] == '=' || opn[0] == '!') && opn[1] == '=';
    if (is_num(m->kind)) return arith || order || equal || (bits && is_int(m->kind));
    if (m->kind == TCS_STRING) return (ol == 1 && opn[0] == '+') || equal;
    if (m->kind == TCS_BOOL) return equal || (ol == 1 && opn[0] == '!');
    return 0;
}

/* Is a type parameter's bound a union (written inline, or named through an alias)? */
static int bound_is_union(tc_check *cc, tc_type *ct) {
    if (!ct) return 0;
    if (ct->kind == TC_T_UNION) return 1;
    tc_sem *cs = tc_lower_type_scoped(cc->sem, cc->scope, ct);
    return cs && cs->kind == TCS_UNION;
}

/* Does every member of a lowered union have a text form under string concatenation (spec 2.9.6)? */
static int union_members_concat(tc_check *cc, tc_sem *m) {
    if (!m) return 0;
    if (m->kind == TCS_UNION) {
        for (int i = 0; i < m->nmembers; i++) if (!union_members_concat(cc, m->members[i])) return 0;
        return m->nmembers > 0;
    }
    if (is_num(m->kind) || m->kind == TCS_BOOL || m->kind == TCS_STRING || is_enum_sem(m)) return 1;
    return m->kind == TCS_NOMINAL && m->decl && tc_is_strenum_decl((tc_decl *)m->decl);
}

/* Does a bare numeric literal adapt to every member of a lowered union bound: an integer literal to
 * numbers, a float literal to floats? */
static int literal_fits_union(tc_check *cc, tc_expr *lit, tc_sem *m) {
    if (!m) return 0;
    if (m->kind == TCS_UNION) {
        for (int i = 0; i < m->nmembers; i++) if (!literal_fits_union(cc, lit, m->members[i])) return 0;
        return m->nmembers > 0;
    }
    { tc_sem *eb = enum_backing(cc, m); if (eb) m = eb; }
    if (is_int_literal(lit)) return is_num(m->kind);
    if (is_float_literal(lit)) return m->kind == TCS_F32 || m->kind == TCS_F64;
    return 0;
}

static tc_sem *generic_operator(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b) {
    tc_type *ba = NULL, *bb = NULL; tc_decl *oa = NULL, *ob = NULL; tc_decl sa, sb;
    int ga = operand_generic(cc, a, &ba, &oa, &sa), gb = operand_generic(cc, b, &bb, &ob, &sb);   /* which operand names a type parameter in scope */
    if (!ga && !gb) return NULL;
    tc_decl *owners[2] = { ga ? oa : NULL, gb && ob != oa ? ob : NULL };   /* each operand's owner may carry the constraint: `(U + T)` on the method, `(T + int)` on the class */
    for (int k = 0; k < 2; k++) {                         /* 1. an operator constraint of this shape on an owning fn, method or class */
        tc_decl *fd = owners[k];
        for (int i = 0; fd && i < fd->nopcons; i++) {
            tc_opcon *o = &fd->opcons[i];
            tc_expr *x = o->expr;
            if (!x || x->kind != TC_E_BINARY || x->op != e->op) continue;
            if (!opnd_matches(cc, fd, x->a, a) || !opnd_matches(cc, fd, x->b, b)) continue;
            return opcon_result_sem(cc, fd, o);
        }
    }
    int len; const char *opn = tc_op_method_name(e->op, &len);
    tc_sem *g = ga ? a : b, *other = ga ? b : a;
    tc_expr *oe = ga ? e->b : e->a;
    tc_type *gbound = ga ? ba : bb;
    tc_method *bme = NULL; tc_sem *br;
    if (opn && bound_is_union(cc, gbound)) {             /* 2. a union bound: what every member supports (spec 2.6.4) */
        tc_sem *bs = generic_constraint(cc, g);
        if (e->op == TC_TOK_PLUS && other->kind == TCS_STRING && union_members_concat(cc, bs)) return P(cc, TCS_STRING);
        if (constraint_op_result(cc, gbound, opn, len, 1, NULL)) {
            int same = other->kind == TCS_NAMED && name_eq(other->name, other->namelen, g->name, g->namelen);
            if (same || literal_fits_union(cc, oe, bs)) return g;
            diag(cc, e, TC_RULE_GENERIC_MISSING_OPERATOR_CONSTRAINT,   /* a union member's operator takes the member itself: only `T op T` is known to every member */
                 "operator on the generic type '%.*s' needs an operand of that type - its union bound provides the operator between two of its values only",
                 g->namelen, g->name);
            return P(cc, TCS_ERROR);
        }
    } else if (opn && ga && (br = constraint_op_result(cc, ba, opn, len, 1, &bme)) != NULL) {  /* the bound's operator is the LEFT operand's method */
        int sd = method_ret_self_depth(bme);              /* the result its method declares (spec 2.6.4, 2.8.1); `-> Self` or no result give the parameter itself */
        return br->kind == TCS_ANY ? g : sd ? self_result_as(cc, g, sd) : br;
    }
    diag(cc, e, TC_RULE_GENERIC_MISSING_OPERATOR_CONSTRAINT,     /* 3. not available */
         "operator cannot be applied to the generic type '%.*s' - a type constraint does not provide operators",
         g->namelen, g->name);
    return P(cc, TCS_ERROR);
}

/* `void` has NO inhabitants. Nothing produces a void value, so a void expression cannot be
 * bound, compared, concatenated, stored in a literal or cast. Calling a void function as a
 * STATEMENT is the one legal use and never reaches here.
 *
 * Most misuses are already caught by assignability against a target type — TCE30001 on an
 * annotated let, TCE30001 on an argument. This is for the positions with NO target to compare
 * against, where the void simply propagated and only IR validation noticed, as an internal
 * error rather than a diagnosis. */
int void_read(const tc_expr *e) {
    return e->kind == TC_E_IDENT || e->kind == TC_E_MEMBER ||
           (e->kind == TC_E_INDEX && e->a && e->a->sem && ((tc_sem *)e->a->sem)->kind == TCS_ARRAY);
}

int void_not_a_value(tc_check *cc, tc_expr *e, tc_sem *t, const char *pos) {
    if (!t || t->kind != TCS_VOID) return 0;
    if (!void_read(e)) diag(cc, e, TC_RULE_EXPR_VOID_VALUE, "'void' has no value - %s", pos);
    return 1;
}

/* The rule for a tuple used as one value: a written `(a, b)` stands only in the function's tail position
 * (TCE05022); a call's tuple result is taken apart where it is made (TCE05020). */
tc_rule tuple_value_rule(const tc_expr *e) {
    return e && e->kind == TC_E_TUPLE ? TC_RULE_TUPLE_MISPLACED_VALUE : TC_RULE_TUPLE_NOT_DESTRUCTURED;
}

int tuple_not_destructured(tc_check *cc, tc_expr *e, tc_sem *t) {
    if (!t || t->kind != TCS_TUPLE) return 0;
    if (e && e->kind == TC_E_TUPLE) diag(cc, e, TC_RULE_TUPLE_MISPLACED_VALUE, "a tuple value stands only where it is the function's result");
    else diag(cc, e, TC_RULE_TUPLE_NOT_DESTRUCTURED, "a tuple is taken apart at once: write 'let (a, b) = ...' first");
    return 1;
}

void tuple_kept(tc_check *cc, tc_expr *e) {
    diag(cc, e, TC_RULE_TUPLE_MISPLACED_VALUE, "a tuple value stands only where it is the function's result: this branch's value is kept");
}

static tc_decl *type_decl_of(tc_sem *t) {
    if (!t || t->kind != TCS_NOMINAL || !t->decl || sem_is_builtin_decl(t->decl)) return NULL;
    tc_decl *d = (tc_decl *)t->decl;
    return d->kind == TC_D_TYPE && d->aliased ? d : NULL;
}

static int sem_decl_is(tc_sem *t, int kind) {
    tc_decl *d = type_decl_of(t);
    return d && d->aliased->kind == kind;
}

static int strenum_has(const tc_type *e, const char *s, int len) {
    for (int i = 0; i < e->nsenum; i++)
        if (name_eq(e->senum[i], e->senumlens[i], s, len)) return 1;
    return 0;
}

/* Whether `e` is a string literal naming a case of the string union `t`. */
int strenum_names_literal(tc_sem *t, const tc_expr *e) {
    return e && e->kind == TC_E_STR && strenum_has(type_decl_of(t)->aliased, e->tok.start, (int)e->tok.len);
}

static is_answer is_strenum_against(tc_sem *src, tc_sem *t) {
    if (src->kind == TCS_STRING) return IS_AT_RUNTIME;
    const tc_type *a = type_decl_of(src)->aliased, *b = type_decl_of(t)->aliased;
    int in = 0;
    for (int i = 0; i < a->nsenum; i++) in += strenum_has(b, a->senum[i], a->senumlens[i]);
    return in == a->nsenum ? IS_ALWAYS : in == 0 ? IS_NEVER : IS_AT_RUNTIME;
}

static int class_fits_iface(tc_check *cc, tc_decl *cls, tc_sem *t) {
    if (t->kind == TCS_JOIN) {
        for (int i = 0; i < t->nmembers; i++)
            if (!class_fits_iface(cc, cls, t->members[i])) return 0;
        return 1;
    }
    const tc_type *it = ((tc_decl *)t->decl)->aliased;
    if (!it->nmethods && !it->nsupers) return 1;
    return tc_nominal_implements(cc->sem, cc->scope, cls, t) ||
           tc_satisfies_iface_strict(cc->sem, cc->scope, cls, (tc_decl *)t->decl);
}

static is_answer is_of_non_null(tc_check *cc, tc_sem *src, tc_sem *t) {
    int t_iface = t->kind == TCS_JOIN || sem_decl_is(t, TC_T_INTERFACE);
    if (src->kind == TCS_JOIN || sem_decl_is(src, TC_T_INTERFACE))
        return t_iface || (sem_decl_is(t, TC_T_CLASS) && class_fits_iface(cc, (tc_decl *)t->decl, src)) ? IS_AT_RUNTIME : IS_NEVER;
    if (sem_decl_is(src, TC_T_VARIANT)) {
        if (t->kind == TCS_NOMINAL && t->decl != src->decl && sem_decl_is(t, TC_T_VARIANT)) return variant_is_answer(cc, src, t);
        if (t->kind != TCS_NOMINAL || t->decl != src->decl) return IS_NEVER;
        if (!t->ctor) return IS_ALWAYS;
        if (!src->ctor) return IS_AT_RUNTIME;
        return name_eq(src->ctor, src->ctorlen, t->ctor, t->ctorlen) ? IS_ALWAYS : IS_NEVER;
    }
    if (src->kind == TCS_STRING || sem_decl_is(src, TC_T_STRENUM)) {
        if (t->kind == TCS_STRING) return IS_ALWAYS;
        return sem_decl_is(t, TC_T_STRENUM) ? is_strenum_against(src, t) : IS_NEVER;
    }
    if (sem_decl_is(src, TC_T_CLASS) && t_iface)
        return class_fits_iface(cc, (tc_decl *)src->decl, t) ? IS_ALWAYS : IS_NEVER;
    if (is_enum_sem(src) && is_enum_sem(t)) return tc_sem_assignable(cc->sem, src, t) ? IS_ALWAYS : IS_NEVER;
    return src == t ? IS_ALWAYS : IS_NEVER;
}

/* Spec 2.9.17: the operand's type decides the test, or leaves it to the running program. */
is_answer is_answer_of(tc_check *cc, tc_sem *src, tc_sem *t) {
    if (!src || !t || t->kind == TCS_NULL || t->kind == TCS_ERROR || src->kind == TCS_ERROR ||
        src->kind == TCS_ANY || t->kind == TCS_ANY || src->kind == TCS_NEVER ||
        tc_sem_contains_named(src) || tc_sem_contains_named(t)) return IS_AT_RUNTIME;
    int src_null = src->kind == TCS_NULLABLE;
    tc_sem *base = tc_sem_unqual(cc->sem, src_null ? src->elem : src);
    tc_sem *want = tc_sem_unqual(cc->sem, t->kind == TCS_NULLABLE ? t->elem : t);
    is_answer a = is_of_non_null(cc, base, want);
    if (src_null && a == IS_ALWAYS) return IS_UNLESS_NULL;
    return a;
}

/* The one numeric type of two operands: theirs when they agree, else the type an unsuffixed literal
 * adapts to. NULL when they mix. */
static tc_sem *numeric_operand_type(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b) {
    tc_sem *t = a->kind == b->kind ? a : num_literal_join(e->a, a, e->b, b);
    if (t) { check_literal_range(cc, e->a, t->kind); check_literal_range(cc, e->b, t->kind); }
    return t;
}

static tc_sem *bad_operand(tc_check *cc, tc_expr *e, const char *msg) {
    diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "%s", msg);
    return P(cc, TCS_ERROR);
}

static tc_sem *mixed_operands(tc_check *cc, tc_expr *e) {
    diag(cc, e, TC_RULE_EXPR_MIXED_NUMERIC_OPERANDS, "operands have different numeric types - convert one with 'as'");
    return P(cc, TCS_ERROR);
}

/* The operand as a number when it is an enum with a backing type. */
static tc_sem *numeric_operand(tc_check *cc, tc_sem *t) {
    tc_sem *backing = enum_backing(cc, t);
    return backing ? backing : t;
}

static int is_open_operand(tc_sem_kind k) { return k == TCS_ANY || k == TCS_NAMED || k == TCS_ERROR; }

int is_strenum_sem(const tc_sem *s) {
    return s && s->kind == TCS_NOMINAL && s->decl && !sem_is_builtin_decl(s->decl) && tc_is_strenum_decl((tc_decl *)s->decl);
}

/* Spec 2.9.6, 2.9.7: the types string concatenation turns into text, and `#` serializes built in. */
int has_text_form(tc_check *cc, tc_sem *s) {
    (void)cc;
    if (!s) return 0;
    return is_num(s->kind) || s->kind == TCS_BOOL || is_string_sem(s) || is_enum_sem(s);
}

int is_string_sem(const tc_sem *s) { return s && (s->kind == TCS_STRING || is_strenum_sem(s)); }

tc_sem *check_arith(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b) {
    if (a->kind == TCS_NEVER || b->kind == TCS_NEVER) return P(cc, TCS_NEVER);  /* bottom absorbs */
    if (e->op == TC_TOK_PLUS && (is_string_sem(a) || is_string_sem(b))) {   /* concat */
        if (a->kind == TCS_NAMED || b->kind == TCS_NAMED) { tc_sem *oc = generic_operator(cc, e, a, b); if (oc) return oc; }
        tc_sem *other = is_string_sem(a) ? b : a;
        if (has_text_form(cc, other) || is_open_operand(other->kind)) return P(cc, TCS_STRING);
        char on[128]; tc_sem_to_string(other, on, sizeof on);
        diag(cc, e, TC_RULE_EXPR_BAD_CONCATENATION, "'%s' has no text form: a string is joined with a string, a number, a bool, an enum or a string union", on);
        return P(cc, TCS_ERROR);
    }
    if (a->kind == TCS_STRUCT || b->kind == TCS_STRUCT) {   /* a struct is an operand only on the left, through its prototype's method */
        diag(cc, e, e->op == TC_TOK_PLUS ? TC_RULE_EXPR_BAD_OPERAND : TC_RULE_EXPR_BAD_OPERAND, "a struct is an operand only as the left operand of its own prototype's operator");
        return P(cc, TCS_ERROR);
    }
    a = numeric_operand(cc, a);
    b = numeric_operand(cc, b);
    if (is_num(a->kind) && is_num(b->kind)) {
        tc_sem *t = numeric_operand_type(cc, e, a, b);
        return t ? t : mixed_operands(cc, e);
    }
    { tc_sem *oc = generic_operator(cc, e, a, b); if (oc) return oc; }   /* generic operand: the constraint's result */
    if (is_open_operand(a->kind) || is_open_operand(b->kind)) return P(cc, TCS_ANY);
    return bad_operand(cc, e, "arithmetic operator requires numeric operands");
}

tc_sem *check_bitwise(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b) {
    if (a->kind == TCS_NEVER || b->kind == TCS_NEVER) return P(cc, TCS_NEVER);
    a = numeric_operand(cc, a);
    b = numeric_operand(cc, b);
    if (is_num(a->kind) && is_num(b->kind)) {
        if (!is_int(a->kind) || !is_int(b->kind)) {
            diag(cc, e, TC_RULE_EXPR_BITWISE_FLOAT, "bitwise operator on a floating-point operand");
            return P(cc, TCS_ERROR);
        }
        tc_sem *t = numeric_operand_type(cc, e, a, b);
        return t ? t : mixed_operands(cc, e);
    }
    { tc_sem *oc = generic_operator(cc, e, a, b); if (oc) return oc; }   /* generic operand: the constraint's result */
    if (is_open_operand(a->kind) || is_open_operand(b->kind)) return P(cc, TCS_ANY);
    return bad_operand(cc, e, "bitwise operator requires integer operands");
}

/* a string-enum and a plain string compare cleanly — a string-enum value *is* one of its string cases */
static int strenum_string_pair(tc_sem *a, tc_sem *b) {
    return (a->kind == TCS_NOMINAL && a->decl && tc_is_strenum_decl((tc_decl *)a->decl) && b->kind == TCS_STRING)
        || (b->kind == TCS_NOMINAL && b->decl && tc_is_strenum_decl((tc_decl *)b->decl) && a->kind == TCS_STRING);
}

static void check_equality(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b) {
    tc_sem *pa = a->kind == TCS_NULLABLE ? a->elem : a, *pb = b->kind == TCS_NULLABLE ? b->elem : b;
    if (is_open_operand(pa->kind) || is_open_operand(pb->kind) || a->kind == TCS_NEVER || b->kind == TCS_NEVER) return;
    if (is_num(pa->kind) && is_num(pb->kind)) {
        if (!numeric_operand_type(cc, e, pa, pb)) mixed_operands(cc, e);
        return;
    }
    if (a->kind == TCS_NULL || b->kind == TCS_NULL) {
        if (!tc_sem_assignable(cc->sem, a, b) && !tc_sem_assignable(cc->sem, b, a))
            diag(cc, e, TC_RULE_IS_DECIDED, "comparing a value that is never null to null");
        return;
    }
    if (names_scope_param(cc, a, 0) || names_scope_param(cc, b, 0)) return;
    int enum_and_number = (is_enum_sem(pa) && is_num(pb->kind)) || (is_enum_sem(pb) && is_num(pa->kind));
    if (enum_and_number || !(assignable_ctx(cc, e->b, pb, pa) || assignable_ctx(cc, e->a, pa, pb) || strenum_string_pair(pa, pb)))
        diag(cc, e, TC_RULE_EXPR_INCOMPATIBLE_COMPARISON, "comparing values of unrelated types");
}

static void check_ordering(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b) {
    if (a->kind != TCS_NEVER && b->kind != TCS_NEVER && generic_operator(cc, e, a, b)) return;
    if (is_open_operand(a->kind) || is_open_operand(b->kind) || a->kind == TCS_NEVER || b->kind == TCS_NEVER ||
        a->kind == TCS_NULLABLE || b->kind == TCS_NULLABLE) return;
    if (is_num(a->kind) && is_num(b->kind)) {
        if (!numeric_operand_type(cc, e, a, b)) mixed_operands(cc, e);
        return;
    }
    if (is_enum_sem(a) && is_enum_sem(b)) {
        if (a->decl != b->decl && !tc_sem_assignable(cc->sem, a, b) && !tc_sem_assignable(cc->sem, b, a))
            diag(cc, e, TC_RULE_EXPR_INCOMPATIBLE_COMPARISON, "comparing values of two different enums");
        return;
    }
    bad_operand(cc, e, "ordering takes two numbers or two values of the same enum");
}

tc_sem *check_compare(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b) {
    if (e->op == TC_TOK_EQ || e->op == TC_TOK_NE) check_equality(cc, e, a, b);
    else check_ordering(cc, e, a, b);
    return P(cc, TCS_BOOL);
}

/* operator → its overload-method name (operators are methods named after the symbol) */
const char *tc_op_method_name(tc_token_kind op, int *len) {
#define O(tok, s) case tok: *len = (int)(sizeof(s) - 1); return s;
    switch ((int)op) {
        O(TC_TOK_PLUS, "+") O(TC_TOK_MINUS, "-") O(TC_TOK_STAR, "*")
        O(TC_TOK_SLASH, "/") O(TC_TOK_PERCENT, "%")
        O(TC_TOK_LT, "<") O(TC_TOK_GT, ">") O(TC_TOK_LE, "<=") O(TC_TOK_GE, ">=")
        O(TC_TOK_EQ, "==") O(TC_TOK_NE, "!=")
        O(TC_TOK_AMP, "&") O(TC_TOK_PIPE, "|") O(TC_TOK_CARET, "^") O(TC_TOK_SHL, "<<")
        O(TC_OP_SHR, ">>")
        default: *len = 0; return NULL;
    }
#undef O
}

/* If `a` is a class instance overloading `op`, return the operator method's
 * (generic-substituted) result type; otherwise NULL. When `b` (the right operand) is
 * given, pick the overload whose parameter matches it (`m1 * m2` vs `m1 * 2.0f`). */
tc_sem *try_operator(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b, tc_token_kind op) {
    int len; const char *nm = tc_op_method_name(op, &len);
    if (!nm) return NULL;
    {   /* `a + 1` with `a: T`, `T: A | B`: every alternative's operator; a comparison none declares keeps its built-in rule */
        int cmp = op == TC_TOK_EQ || op == TC_TOK_NE || op == TC_TOK_LT || op == TC_TOK_GT || op == TC_TOK_LE || op == TC_TOK_GE;
        tc_sem *us = union_bound_operator(cc, e, a, nm, len, e && b ? &e->b : NULL, b ? &b : NULL, b ? 1 : 0, cmp);
        if (us) return us->kind == TCS_FUNCTION ? us->elem : us;
    }
    tc_sem *ra = call_receiver(cc, a, nm, len);            /* `a < b` with `a: T` bounded: the bound's operator; a join offers
                                                            * every member's overloads, as for a method call */
    if (ra->kind != TCS_NOMINAL && ra->kind != TCS_JOIN) return NULL;
    tc_sem *args[1] = { b }; tc_sem *sig = NULL; int outcome = TC_OVL_NONE;
    tc_expr **saved_args = cc->ovl_args;                   /* the operand is the argument of the operator's call (spec 3.4.2) */
    cc->ovl_args = e && b ? &e->b : NULL; cc->ovl_literal_ambiguous = 0;
    tc_method *me = resolve_method_overload(cc, ra, nm, len, b ? args : NULL, b ? 1 : 0, 1, &sig, &outcome);   /* by the right operand */
    cc->ovl_args = saved_args;
    if (me && sig && b && sig->nmembers != 1) return NULL;   /* a binary use needs the one-operand header; a unary `-()` is not it */
    if (e && b && cc->ovl_literal_ambiguous)
        diag(cc, e, TC_RULE_LITERAL_AMBIGUOUS, "a literal operand of '%.*s' could take more than one numeric type - give it a suffix", len, nm);
    if (e && b && outcome == TC_OVL_AMBIGUOUS)
        diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' operator accepts this operand", len, nm);
    if (me && sig) {
        if (e) e->rmethod = me;
        if (self_call_hidden(cc, e, a, me)) return sig->elem;   /* `x < y` on interface values with `fn <(other: Self)` */
        if (e && b && me->ngenerics > 0 && sig->nmembers == 1) {   /* `fn *<U>(o: U)`: the operand binds the operator's own type parameters */
            if (!mentions_method_generic(sig->members[0], me) && !arg_fits(cc, e->b, b, sig, 0)) {
                diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%.*s' of this type does not accept the right operand type", len, nm);
                diag_explain(cc, b, sig->members[0]);
            }
            return bind_method_generics(cc, e, me, sig, ra, &e->b, args, 1);
        }
        { int sd = a->kind == TCS_NAMED ? method_ret_self_depth(me) : 0;   /* `-> Self` through a bound: the type parameter itself */
          if (sd) {
            if (e && b && sig->nmembers == 1 && !arg_fits(cc, e->b, b, sig, 0)) {
                diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%.*s' of this type does not accept the right operand type", len, nm);
                diag_explain(cc, b, sig->members[0]);
            }
            return self_result_as(cc, a, sd);
          } }
        if (e && b && sig->nmembers == 1 && !arg_fits(cc, e->b, b, sig, 0)) {   /* no overload takes this operand */
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%.*s' of this type does not accept the right operand type", len, nm);
            diag_explain(cc, b, sig->members[0]);
        }
        return sig->elem;
    }
    tc_sem *m = member_type(cc, NULL, a, nm, len);
    if (!m || m->kind != TCS_FUNCTION) return NULL;
    tc_method *pme = proto_method_decl(cc, a, nm, len, b ? 1 : 0);   /* an instance of a generic struct: its prototype's operator */
    if (e) e->rmethod = pme;
    if (e && b && m->nmembers == 1 && !(pme && pme->ngenerics > 0 && mentions_method_generic(m->members[0], pme)) && !arg_fits(cc, e->b, b, m, 0)) {
        diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%.*s' of this type does not accept the right operand type", len, nm);
        diag_explain(cc, b, m->members[0]);
    }
    return m->elem;
}

/* Does type `t` support operator `op`? (for operator-constraint satisfaction, TCE06004).
 * Conservative: only a *plain struct* (no built-in operators, prototype unknowable here)
 * is flagged, and only for the clearly-binary arithmetic/comparison operators. Everything
 * else — numerics, classes, builtins, generics, unary/bitwise/logical ops — is assumed ok. */
static int op_ok_on(tc_check *cc, tc_sem *t, tc_token_kind op, int arity) {
    int len; const char *nm = tc_op_method_name(op, &len);
    if (!nm) {
        switch ((int)op) {
            case TC_TOK_TILDE: nm = "~"; len = 1; break;  case TC_TOK_BANG: nm = "!"; len = 1; break;
            case TC_TOK_INC: nm = "++"; len = 2; break;   case TC_TOK_DEC: nm = "--"; len = 2; break;
            default: return 1;                           /* an operator this check does not model */
        }
    }
    if (t->kind == TCS_NOMINAL && t->decl) {              /* a class or interface: the method with that arity; one with its own type
                                                           * parameters has no result of its own and satisfies no constraint */
        tc_decl *d = (tc_decl *)t->decl;
        if (d->kind == TC_D_TYPE && d->aliased && (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_INTERFACE)) {
            const tc_method *me = nominal_operator_by_arity(cc, d, nm, len, arity, 0);
            return me != NULL && me->ngenerics == 0;
        }
        if (is_enum_sem(t)) return union_member_supports(cc, t, nm, len);
        return 1;
    }
    if (t->kind == TCS_STRUCT) {                          /* a struct: its prototype's method with that arity */
        if (!t->name || !t->namelen) return 0;
        tc_method *pme = proto_method_decl(cc, t, nm, len, arity);
        return pme != NULL && pme->ngenerics == 0;
    }
    if (t->kind == TCS_NAMED && scope_param_in(cc, t, 0)) {   /* a type parameter of the body being checked: what it proves */
        tc_type *bound = NULL; tc_decl *owner = NULL; tc_decl scratch;
        if (!operand_generic(cc, t, &bound, &owner, &scratch)) return 1;
        for (int i = 0; owner && i < owner->nopcons; i++) {   /* the declaration's own constraint names the operator on this parameter */
            tc_expr *x = owner->opcons[i].expr;
            if (!x || x->op != op) continue;
            if (x->kind == TC_E_BINARY && opnd_matches(cc, owner, x->a, t)) return 1;
            if (x->kind == TC_E_UNARY && opnd_matches(cc, owner, x->a, t)) return 1;
        }
        if (!bound) return 0;
        if (constraint_op_result(cc, bound, nm, len, arity, NULL)) return 1;   /* the bound's class or interface declares it */
        tc_sem *bs = generic_constraint(cc, t);
        if (bs && (is_num(bs->kind) || bs->kind == TCS_STRING || bs->kind == TCS_BOOL)) return 1;   /* a primitive bound: the built-in operator */
        if (bs && bs->kind == TCS_UNION) {                   /* a union of primitives: every member built-in */
            int all = 1;
            for (int i = 0; i < bs->nmembers; i++) if (!is_num(bs->members[i]->kind) && bs->members[i]->kind != TCS_STRING) all = 0;
            if (all) return 1;
        }
        if (bs && bs->kind == TCS_STRUCT) return op_ok_on(cc, bs, op, arity);
        return 0;
    }
    if (is_num(t->kind) || t->kind == TCS_BOOL || t->kind == TCS_STRING)   /* a primitive: the operator must apply to it */
        return arity == 0 ? prim_supports_unary(t, nm) : union_member_supports(cc, t, nm, len);
    return 1;                                             /* builtins, a callee's free parameter: assumed ok */
}

/* Is every operator in a constraint expression applicable to the bound operand types? */
/* Does the right operand type `rr` fit the operator `op` of the left operand type `l`? A class,
 * interface or prototype'd struct: the one-parameter method's parameter; a number: a number; a
 * string `+`: anything; an unknown side is assumed to fit. */
static int op_right_fits(tc_check *cc, tc_sem *l, tc_sem *rr, tc_token_kind op) {
    if (!l || !rr || rr->kind == TCS_ANY || rr->kind == TCS_ERROR || rr->kind == TCS_NAMED) return 1;
    if (op == TC_TOK_PLUS && (l->kind == TCS_STRING || rr->kind == TCS_STRING))   /* concatenation: the other side has a text form */
        return union_members_concat(cc, l->kind == TCS_STRING ? rr : l);
    int len; const char *nm = tc_op_method_name(op, &len);
    if (!nm) return 1;
    tc_sem *sig = NULL;
    if (l->kind == TCS_NOMINAL && l->decl) {
        if (!bound_operator_pick(cc, l, op, 1, rr, &sig)) return 1;   /* no operator at all: op_ok_on reports it */
    } else if (l->kind == TCS_STRUCT && l->name && l->namelen) sig = proto_method_arity(cc, l, nm, len, 1);
    if (sig && sig->kind == TCS_FUNCTION && sig->nmembers == 1 && sig->members[0] && sig->members[0]->kind != TCS_NAMED)
        return assignable_ctx(cc, NULL, rr, sig->members[0]);
    if (is_num(l->kind)) return is_num(rr->kind);
    return 1;
}

int opcon_satisfied(tc_check *cc, tc_expr *e, tc_gbind *b, int nb) {
    if (!e) return 1;
    if (e->kind == TC_E_UNARY)
        return opcon_satisfied(cc, e->a, b, nb) && op_ok_on(cc, eval_opcon(cc, e->a, b, nb), e->op, 0);
    if (e->kind == TC_E_BINARY) {
        tc_sem *l = eval_opcon(cc, e->a, b, nb), *rr = eval_opcon(cc, e->b, b, nb);
        return opcon_satisfied(cc, e->a, b, nb) && opcon_satisfied(cc, e->b, b, nb) &&
               op_ok_on(cc, l, e->op, 1) && op_right_fits(cc, l, rr, e->op);
    }
    return 1;
}

/* Is `t` (possibly nullable) a nominal interface type? Used to pick the right
 * diagnostic: an interface-typed slot that rejects its value is TCE30001, not TCE30001. */
int is_iface_nominal(tc_sem *t) {
    if (t->kind == TCS_NULLABLE) t = t->elem;
    if (t->kind != TCS_NOMINAL) return 0;
    tc_decl *d = (tc_decl *)t->decl;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_INTERFACE;
}

/* A value type whose const-ness is deep: a struct or tuple, possibly nullable. A generic struct
 * (`Box<int>`) and a recursive back-edge (`next: Node?`) are nominals over a struct decl — the
 * same thing. */
int sem_is_value_struct(tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t) return 0;
    if (t->kind == TCS_STRUCT || t->kind == TCS_TUPLE) return 1;
    if (t->kind != TCS_NOMINAL || !t->decl || sem_is_builtin_decl(t->decl)) return 0;
    tc_decl *d = (tc_decl *)t->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRUCT;
}

int sem_readonly(const tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t) return 0;
    if (tc_sem_is_const(t)) return 1;
    if ((t->kind != TCS_UNION && t->kind != TCS_TUPLE) || !t->nmembers) return 0;
    int any = 0;
    for (int i = 0; i < t->nmembers; i++) {
        if (sem_readonly(t->members[i])) any = 1;
        else if (t->members[i]->kind >= TCS_NULLABLE) return 0;
    }
    return any;
}

int sem_holds_readonly(const tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    return t && t->kind == TCS_ARRAY && (sem_readonly(t->elem) || sem_holds_readonly(t->elem));
}

tc_sem *read_through(tc_check *cc, const tc_sem *from, tc_sem *result) {
    return result && sem_readonly(from) ? tc_sem_const(cc->sem, result) : result;
}

/* A parameter without `mut` takes a read-only argument, or an array of read-only elements, in its
 * const form. A method that keeps its arguments in its receiver (`push`, `copyFrom` of an array)
 * takes only a read-only argument so: an element kept there would allow writes. */
static tc_sem *param_view(tc_check *cc, tc_sem *from, tc_sem *sig, int i, int kept) {
    tc_sem *to = sig->members[i];
    return (sem_readonly(from) || (!kept && sem_holds_readonly(from))) && !tc_sem_param_mut(sig, i) ? tc_sem_const(cc->sem, to) : to;
}

tc_sem *arg_receiver(tc_check *cc, tc_sem *from, tc_sem *sig, int i) {
    return param_view(cc, from, sig, i, 0);
}

int arg_fits(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *sig, int i) {
    return assignable_ctx(cc, e, from, param_view(cc, from, sig, i, 0));
}

int arg_fits_kept(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *sig, int i) {
    return assignable_ctx(cc, e, from, param_view(cc, from, sig, i, 1));
}

static int only_const_stops(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *to) {
    if (!sem_readonly(from) || sem_readonly(to)) return 0;
    tc_sem *read = tc_sem_const(cc->sem, to);
    return read != to && assignable_ctx(cc, e, from, read);
}

static tc_sem *literal_target(tc_check *cc, tc_sem *t) {
    if (t->kind == TCS_NULLABLE) t = t->elem;
    return t->kind == TCS_STRUCT ? t : sem_is_value_struct(t) ? tc_lower_struct_instance(cc->sem, t) : NULL;
}

static tc_sem *spread_fields(tc_check *cc, tc_expr *item) {
    tc_sem *t = type_of(cc, item);
    return t->kind == TCS_STRUCT ? t : t->kind == TCS_NOMINAL ? literal_target(cc, t) : NULL;
}

static int field_index(const tc_sem *fields, const char *name, int len) {
    for (int i = 0; i < fields->nmembers; i++)
        if (name_eq(fields->fnames[i], fields->fnamelens[i], name, len)) return i;
    return -1;
}

/* Spec 2.9.11: a field written beside a spread that copies it keeps the copied field's type. Is field
 * `at` of the literal such a field with a value of another type? */
int spread_override_fault(tc_check *cc, tc_expr *lit, int at) {
    if (!lit || lit->kind != TC_E_STRUCT || !lit->fspread || !lit->fnames || !lit->fnames[at]) return 0;
    for (int i = 0; i < lit->nlist; i++) {
        tc_sem *copied = lit->fspread[i] ? spread_fields(cc, lit->list[i]) : NULL;
        int k = copied ? field_index(copied, lit->fnames[at], lit->fnamelens[at]) : -1;
        if (k < 0) continue;
        tc_sem *ft = copied->members[k], *vt = type_of(cc, lit->list[at]);
        cc->mismatch_muted++;                            /* the spread rule is the one reported */
        int keeps = assignable_ctx(cc, lit->list[at], vt, ft) || (is_int_literal(lit->list[at]) && is_num(ft->kind));
        cc->mismatch_muted--;
        if (!keeps) return 1;
    }
    return 0;
}

static int literal_unknown_field(tc_check *cc, tc_expr *e, tc_sem *target) {
    for (int i = 0; i < e->nlist; i++) {
        if (e->fnames[i]) {
            if (field_index(target, e->fnames[i], e->fnamelens[i]) < 0) return 1;
            continue;
        }
        tc_sem *copied = e->fspread && e->fspread[i] ? spread_fields(cc, e->list[i]) : NULL;
        for (int j = 0; copied && j < copied->nmembers; j++)
            if (field_index(target, copied->fnames[j], copied->fnamelens[j]) < 0) return 1;
    }
    return 0;
}

/* A named struct literal that gives no value for one of its target's fields, directly or by a spread. */
static int literal_leaves_out(tc_check *cc, tc_expr *e, tc_sem *to) {
    if (!e || !to || e->kind != TC_E_STRUCT || !e->fnames) return 0;
    tc_sem *target = literal_target(cc, to);
    if (!target) return 0;
    for (int j = 0; j < target->nmembers; j++) {
        int given = 0;
        for (int i = 0; i < e->nlist && !given; i++) {
            if (e->fnames[i]) { given = name_eq(e->fnames[i], e->fnamelens[i], target->fnames[j], target->fnamelens[j]); continue; }
            tc_sem *copied = e->fspread && e->fspread[i] ? spread_fields(cc, e->list[i]) : NULL;
            if (!copied) return 0;                       /* a spread of unknown fields: no claim */
            given = field_index(copied, target->fnames[j], target->fnamelens[j]) >= 0;
        }
        if (!given) return 1;
    }
    return 0;
}

static int literal_spreads_fit(tc_check *cc, tc_expr *e, tc_sem *target) {
    int unknown_source = 0;
    for (int i = 0; i < e->nlist; i++) {
        if (e->fnames[i]) continue;
        tc_sem *copied = e->fspread && e->fspread[i] ? spread_fields(cc, e->list[i]) : NULL;
        if (!copied) { unknown_source = 1; continue; }
        tc_sem *source = type_of(cc, e->list[i]);
        for (int j = 0; j < copied->nmembers; j++) {
            int at = field_index(target, copied->fnames[j], copied->fnamelens[j]), replaced = 0;
            for (int k = i + 1; k < e->nlist && !replaced; k++)
                replaced = e->fnames[k] && name_eq(e->fnames[k], e->fnamelens[k], copied->fnames[j], copied->fnamelens[j]);
            if (at < 0 || (!replaced && !assignable_ctx(cc, NULL, read_through(cc, source, copied->members[j]), target->members[at]))) return 0;
        }
    }
    for (int j = 0; j < target->nmembers && !unknown_source; j++) {
        int given = 0;
        for (int i = 0; i < e->nlist && !given; i++) {
            if (e->fnames[i]) { given = name_eq(target->fnames[j], target->fnamelens[j], e->fnames[i], e->fnamelens[i]); continue; }
            tc_sem *copied = spread_fields(cc, e->list[i]);
            given = copied && field_index(copied, target->fnames[j], target->fnamelens[j]) >= 0;
        }
        if (!given) return 0;
    }
    return 1;
}

static int literal_goes_beyond(tc_check *cc, tc_expr *e, tc_sem *to) {
    if (!e || !to) return 0;
    if (to->kind == TCS_NULLABLE) to = to->elem;
    if (e->kind == TC_E_IF && e->b && e->c) return literal_goes_beyond(cc, e->b, to) || literal_goes_beyond(cc, e->c, to);
    if (e->kind == TC_E_ARRAY && to->kind == TCS_ARRAY) {
        for (int i = 0; i < e->nlist; i++) if (literal_goes_beyond(cc, e->list[i], to->elem)) return 1;
        return 0;
    }
    tc_sem *target = e->kind == TC_E_STRUCT && e->fnames ? literal_target(cc, to) : NULL;
    if (!target) return 0;
    if (literal_unknown_field(cc, e, target)) return 1;
    for (int i = 0; i < e->nlist; i++)
        if (e->fnames[i] && literal_goes_beyond(cc, e->list[i], target->members[field_index(target, e->fnames[i], e->fnamelens[i])])) return 1;
    return 0;
}

static int const_stops_inside(tc_check *cc, tc_sem *from, tc_sem *to);

tc_rule arg_code(tc_check *cc, tc_expr *arg, tc_sem *from, tc_sem *sig, int i, tc_sem *recv, tc_rule other) {
    if (literal_goes_beyond(cc, arg, sig->members[i])) return TC_RULE_LITERAL_UNKNOWN_FIELD;
    if (literal_leaves_out(cc, arg, sig->members[i])) return TC_RULE_LITERAL_MISSING_FIELD;
    while (recv && recv->kind == TCS_NULLABLE) recv = recv->elem;
    int stored = recv && recv->kind == TCS_ARRAY;
    if (stored && from != sig->members[i] && const_stops_inside(cc, from, sig->members[i])) return TC_RULE_MUTABILITY_CONST_ESCAPE;
    if (!tc_sem_param_mut(sig, i) || !only_const_stops(cc, NULL, from, sig->members[i])) return other;
    return stored ? TC_RULE_MUTABILITY_CONST_ESCAPE : TC_RULE_MUTABILITY_CONST_ARGUMENT;
}

/* A literal's element, field or branch holds a read-only reference. */
static int literal_holds_const(tc_check *cc, tc_expr *e) {
    if (!e || (e->kind != TC_E_ARRAY && e->kind != TC_E_STRUCT && e->kind != TC_E_TUPLE)) return 0;
    for (int i = 0; i < e->nlist; i++) {
        tc_expr *el = e->list[i];
        if (!el) continue;
        tc_sem *t = el->kind == TC_E_UNARY && el->op == TC_TOK_ELLIPSIS ? type_of(cc, el->a) : type_of(cc, el);
        if (sem_readonly(t) || literal_holds_const(cc, el)) return 1;
    }
    return 0;
}

void diag_missing_fields_too(tc_check *cc, tc_expr *e, tc_sem *to, tc_rule given) {
    if (given == TC_RULE_LITERAL_UNKNOWN_FIELD && literal_leaves_out(cc, e, to))
        diag(cc, e, TC_RULE_LITERAL_MISSING_FIELD, "the struct literal also leaves out fields of its target type");
}

tc_rule fit_code(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *to, tc_rule other) {
    if (literal_goes_beyond(cc, e, to)) return TC_RULE_LITERAL_UNKNOWN_FIELD;
    if (literal_leaves_out(cc, e, to)) return TC_RULE_LITERAL_MISSING_FIELD;
    if (only_const_stops(cc, e, from, to) || literal_holds_const(cc, e) || (from != to && const_stops_inside(cc, from, to))) return TC_RULE_MUTABILITY_CONST_ESCAPE;
    return from->contains_const || to->contains_const ? TC_RULE_TYPE_MISMATCH : other;
}

static int const_stops_inside(tc_check *cc, tc_sem *from, tc_sem *to) {
    if (from == to) return 1;
    if (!from || !to) return 0;
    if (only_const_stops(cc, NULL, from, to)) return 1;
    if (from->kind != to->kind || from->qualifiers != to->qualifiers) return 0;
    switch (from->kind) {
        case TCS_ARRAY: case TCS_NULLABLE:
            return const_stops_inside(cc, from->elem, to->elem);
        case TCS_STRUCT:
            if (from->nmembers != to->nmembers) return 0;
            for (int i = 0; i < from->nmembers; i++)
                if (!name_eq(from->fnames[i], from->fnamelens[i], to->fnames[i], to->fnamelens[i])) return 0;
            break;
        case TCS_NOMINAL:
            if (from->decl != to->decl || from->nmembers != to->nmembers || from->ctorlen != to->ctorlen ||
                (from->ctorlen && memcmp(from->ctor, to->ctor, (size_t)from->ctorlen))) return 0;
            break;
        case TCS_TUPLE:
            if (from->nmembers != to->nmembers) return 0;
            break;
        default: return 0;
    }
    for (int i = 0; i < from->nmembers; i++)
        if (!const_stops_inside(cc, from->members[i], to->members[i])) return 0;
    return 1;
}

static tc_sem *array_of_const(tc_check *cc, tc_sem *r) {
    tc_sem *a = r->kind == TCS_NULLABLE ? r->elem : r;
    if (a->kind != TCS_ARRAY) return r;
    a = tc_sem_array(cc->sem, tc_sem_const(cc->sem, a->elem));
    return r->kind == TCS_NULLABLE ? tc_sem_nullable(cc->sem, a) : a;
}

static int array_receiver(const tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    return t && t->kind == TCS_ARRAY;
}

tc_sem *const_actual_result(tc_check *cc, tc_expr *e, tc_sem *r) {
    if (!r || tc_sem_const(cc->sem, r) == r || sem_readonly(r)) return r;
    tc_param *ps = NULL; const tc_expr *be = NULL; const tc_stmt *bb = NULL;
    tc_sem *fn = e->a ? (tc_sem *)e->a->sem : NULL;
    if (e->rmethod) { tc_method *m = e->rmethod; ps = m->params; be = m->body_expr; bb = m->body_block; }
    else if (e->rdecl) {
        tc_decl *d = e->rdecl;
        if (d->kind == TC_D_FN) { ps = d->params; be = d->body_expr; bb = d->body_block; fn = fn_sig(cc, d); }
    }
    if (!fn || fn->kind != TCS_FUNCTION) return r;
    for (int i = 0; i < e->nlist && i < fn->nmembers; i++) {
        if (!tc_sem_param_flow(fn, i)) continue;
        tc_sem *at = type_of(cc, e->list[i]);
        int holds = !sem_readonly(at) && sem_holds_readonly(at);   /* only its elements are read-only */
        if (!(sem_readonly(at) || holds) || sem_readonly(fn->members[i]) || (holds && sem_holds_readonly(fn->members[i])) ||
            tc_sem_param_mut(fn, i) || sem_has_named(fn->members[i], 0)) continue;
        if ((be || bb) && ps && ps[i].name && !body_may_return(cc, be, bb, ps[i].name, ps[i].namelen, fn->members[i])) continue;
        if (holds || (tc_sem_returns_new(fn) && array_receiver(r))) return array_receiver(r) ? (sem_holds_readonly(r) ? r : array_of_const(cc, r)) : tc_sem_const(cc->sem, r);
        tc_expr *recv = ps ? NULL : method_receiver(e);
        return recv && array_receiver(type_of(cc, recv)) ? array_of_const(cc, r) : tc_sem_const(cc->sem, r);
    }
    return r;
}

/* What a call through a const receiver hands back from the receiver stays const. */
void const_receiver_call(tc_check *cc, tc_expr *e, tc_sem **rp) {
    tc_expr *recv = method_receiver(e);
    if (!recv || !(e->kind == TC_E_CALL || e->rmethod)) return;
    tc_sem *rt = type_of(cc, recv);
    if (!sem_readonly(rt)) return;
    const char *nm = e->kind == TC_E_CALL ? e->a->name : NULL;
    int nl = e->kind == TC_E_CALL ? e->a->namelen : 0;
    tc_method *m = e->rmethod ? (tc_method *)e->rmethod : nm ? method_of(cc, rt, nm, nl) : NULL;
    if (!m || m->is_static || !m->flows_self) return;
    tc_sem *r = *rp;
    if (!r || sem_readonly(r)) return;
    if (array_receiver(rt) || (m->ret && m->ret->returns_new && array_receiver(r))) *rp = array_of_const(cc, r);
    else if (tc_sem_const(cc->sem, r) != r &&
             ((!m->body_expr && !m->body_block) || body_may_return(cc, m->body_expr, m->body_block, NULL, 0, NULL)))
        *rp = tc_sem_const(cc->sem, r);
}

int type_mentions_const(const tc_type *t) {
    if (!t) return 0;
    if (t->kind == TC_T_CONST || type_mentions_const(t->of)) return 1;
    for (int i = 0; i < t->nlist; i++) if (type_mentions_const(t->list[i])) return 1;
    for (int i = 0; i < t->ngargs; i++) if (type_mentions_const(t->gargs[i])) return 1;
    return 0;
}

static int decl_is(const tc_decl *d, tc_type_kind_ast k) { return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == k; }

typedef struct scoped_home scoped_home;
struct scoped_home { tc_decl *ns; tc_scope *scope; scoped_home *next; };
typedef struct scoped_signature scoped_signature;
struct scoped_signature {
    tc_decl *owner;
    tc_method *method;
    tc_sem *self, *signature;
    scoped_signature *next;
};
typedef struct scoped_frame scoped_frame;
struct scoped_frame {
    tc_sem *from, *to;
    tc_relation_proof_kind kind;
    void *proof;
    int method_depth;
    scoped_frame *previous;
};
typedef struct {
    tc_check *cc;
    tc_scope *caller, *global;
    tc_scope *required_scope;
    const char *required_source;
    const char *source;
    tc_arena temporary;
    int arena_ready;
    scoped_home *homes;
    scoped_signature *signatures;
    scoped_frame *active;
    int readonly, unavailable;
} scoped_proof;

/* External instances must be concrete; declaration formals are substituted by the proof engine. */
static int scoped_evidence_available(tc_sem *type, int external) {
    if (!type) return 0;
    named_scan scan = {0};
    scan.seen = scan.local_seen;
    scan.stack = scan.local_stack;
    scan.capacity = scan.stack_capacity = 32;
    named_scan_push(&scan, type);
    int available = 1;
    while (scan.nstack) {
        tc_sem *current = scan.stack[--scan.nstack];
        if (named_scan_seen(&scan, current)) continue;
        if (current->kind == TCS_ANY || current->kind == TCS_ERROR ||
            (external && current->kind == TCS_NAMED)) {
            available = 0;
            break;
        }
        named_scan_push(&scan, current->elem);
        named_scan_push(&scan, tc_sem_guard_type(current));
        for (int i = 0; i < current->nmembers; i++) named_scan_push(&scan, current->members[i]);
    }
    if (scan.seen != scan.local_seen) free(scan.seen);
    if (scan.stack != scan.local_stack) free(scan.stack);
    return available;
}

static tc_arena *scoped_arena(scoped_proof *p) {
    if (!p->arena_ready) { tc_arena_init(&p->temporary, 4096); p->arena_ready = 1; }
    return &p->temporary;
}

/* Annotation scopes preserve value-name shadows without evaluating sibling declarations. */
static tc_scope *scoped_namespace(scoped_proof *p, tc_decl *owner) {
    if (!owner) return p->required_scope ? p->required_scope : p->caller;
    tc_decl *ns = owner->parent_ns;
    if (!ns) return p->global;
    for (scoped_home *h = p->homes; h; h = h->next) if (h->ns == ns) return h->scope;
    tc_scope *hint = p->homes ? p->homes->scope : p->caller;
    tc_scope *scope = tc_scope_decl_home(scoped_arena(p), p->global, hint, owner);
    scoped_home *entry = tc_arena_alloc(scoped_arena(p), sizeof(*entry));
    *entry = (scoped_home){ns, scope, p->homes}; p->homes = entry;
    return scope;
}

static tc_scope *scoped_owner(scoped_proof *p, tc_decl *owner, tc_method *method) {
    tc_scope *scope = tc_scope_new(scoped_arena(p), scoped_namespace(p, owner));
    if (owner) for (int i = 0; i < owner->ngenerics; i++)
        tc_scope_add(scope, TC_SYM_GENERIC, owner->generics[i].name, owner->generics[i].namelen, NULL);
    tc_scope_add(scope, TC_SYM_GENERIC, "Self", 4, NULL);
    if (method) for (int i = 0; i < method->ngenerics; i++)
        tc_scope_add(scope, TC_SYM_GENERIC, method->generics[i].name, method->generics[i].namelen, NULL);
    return scope;
}

/* Method-local symbols stay rigid and never borrow an unrelated caller's bound. */
static tc_sem *scoped_method_name(scoped_proof *p, tc_method *method, int index) {
    char name[96];
    int len = snprintf(name, sizeof(name), "$method$%p$%d", (void *)method, index);
    if (len < 0 || (size_t)len >= sizeof(name)) abort();
    tc_sem *found = NULL;
    tc_sem_ctx *sem = p->cc->sem;
    tc_mutex_lock(&sem->lock);
    for (size_t i = 0; i < sem->nnamed; i++)
        if (name_eq(sem->named[i]->name, sem->named[i]->namelen, name, len)) {
            found = sem->named[i]; break;
        }
    tc_mutex_unlock(&sem->lock);
    return found ? found : tc_sem_named(sem, tc_arena_strndup(sem->arena, name, (size_t)len), len);
}

static tc_sem *scoped_type(void *user, tc_decl *owner, tc_sem *self, tc_type *type) {
    scoped_proof *p = user;
    const char *previous = tc_scope_cur_src();
    const char *source = owner ? owner->src_path
        : p->required_scope ? p->required_source : p->source;
    tc_scope_prefer_src(source, p->cc->module);
    tc_sem *result = tc_lower_type_scoped(p->cc->sem, scoped_owner(p, owner, NULL), type);
    tc_gbind bind = {"Self", 4, self};
    if (self) result = tc_subst(p->cc->sem, result, &bind, 1);
    leave_decl_src(p->cc, previous);
    if (p->readonly && !scoped_evidence_available(result, 0)) {
        p->unavailable = 1;
        return NULL;
    }
    return result;
}

static tc_sem *scoped_method(void *user, tc_decl *owner, tc_sem *self, tc_method *method) {
    scoped_proof *p = user;
    for (scoped_signature *e = p->signatures; e; e = e->next)
        if (e->owner == owner && e->method == method && e->self == self) return e->signature;
    const char *previous = tc_scope_cur_src();
    const char *source = owner ? owner->src_path
        : p->required_scope ? p->required_source : p->source;
    tc_scope_prefer_src(source, p->cc->module);
    tc_scope *scope = scoped_owner(p, owner, method);
    int n = method->nparams, nb = method->ngenerics;
    if (n < 0 || nb < 0 || nb == INT_MAX || (size_t)n + 1 > SIZE_MAX / sizeof(tc_sem *) ||
        (size_t)nb + 1 > SIZE_MAX / sizeof(tc_gbind)) abort();
    tc_sem **params = tc_arena_alloc(scoped_arena(p), ((size_t)n + 1) * sizeof(*params));
    for (int i = 0; i < n; i++) params[i] = method->params[i].type
        ? tc_lower_type_scoped(p->cc->sem, scope, method->params[i].type) : P(p->cc, TCS_ANY);
    int interface_result = owner ? decl_is(owner, TC_T_INTERFACE)
        : !method->body_expr && !method->body_block;
    int synthetic_result = owner && owner->common_origin && !method->ret;
    tc_sem *result = method->ret ? tc_lower_type_scoped(p->cc->sem, scope, method->ret)
        : synthetic_result ? (tc_sem *)method->sem_ret
        : interface_result ? P(p->cc, TCS_VOID)
        : p->readonly ? (tc_sem *)method->sem_ret : infer_method_ret(p->cc, owner, method);
    if ((p->readonly || synthetic_result) && !scoped_evidence_available(result, 0)) {
        p->unavailable = 1;
        leave_decl_src(p->cc, previous);
        return NULL;
    }
    tc_sem *signature = tc_lower_function_scoped(p->cc->sem, scope, method->params, params, n,
                                                method->ret, result, method->is_cfn);
    tc_gbind *binds = tc_arena_alloc(scoped_arena(p), ((size_t)nb + 1) * sizeof(*binds));
    for (int i = 0; i < nb; i++) binds[i] = (tc_gbind){method->generics[i].name,
        method->generics[i].namelen, scoped_method_name(p, method, i)};
    if (self) binds[nb++] = (tc_gbind){"Self", 4, self};
    if (nb) signature = tc_subst(p->cc->sem, signature, binds, nb);
    leave_decl_src(p->cc, previous);
    if (p->readonly && !scoped_evidence_available(signature, 0)) {
        p->unavailable = 1;
        return NULL;
    }
    scoped_signature *entry = tc_arena_alloc(scoped_arena(p), sizeof(*entry));
    *entry = (scoped_signature){owner, method, self, signature, p->signatures};
    p->signatures = entry;
    return signature;
}

/* A resolved generic reference is not rebound by a later value-name shadow. */
static tc_sym *semantic_generic_symbol(tc_scope *scope, const tc_sem *type) {
    if (!type || type->kind != TCS_NAMED) return NULL;
    for (tc_scope *s = scope; s; s = s->parent)
        for (int i = 0; i < s->nsyms; i++) {
            tc_sym *symbol = &s->syms[i];
            if (symbol->kind == TC_SYM_GENERIC &&
                name_eq(symbol->name, symbol->namelen, type->name, type->namelen)) return symbol;
        }
    return NULL;
}

static int scoped_nominal(void *user, tc_sem *from, tc_sem *to);
static int scoped_symbolic(void *user, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind);
static tc_decl *scoped_variant_decl(tc_sem *type);
static int scoped_variant_matches(scoped_proof *p, tc_sem *from, tc_sem *to,
                                  unsigned char *rows, int *considered);

static int scoped_bound(void *user, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind,
                        const tc_subtype_proof_bridge *bridge) {
    scoped_proof *p = user;
    if (!from || !to || !bridge || p->readonly) return 0;
    if (from == to) return from->kind != TCS_ANY && from->kind != TCS_ERROR;
    if (kind == TC_REL_IDENTITY || from->kind != TCS_NAMED) return 0;
    for (scoped_frame *f = p->active; f; f = f->previous)
        if (f->from == from && f->to == to && f->kind == kind && f->proof == bridge->relation.user &&
            bridge->method_depth <= f->method_depth) return 0;
    const char *previous = tc_scope_cur_src();
    tc_scope_prefer_src(p->source, p->cc->module);
    tc_sym *sym = semantic_generic_symbol(p->caller, from);
    tc_sem *bound = sym && sym->kind == TC_SYM_GENERIC
        ? (sym->decl_type ? sym->decl_type : sym->type) : NULL;
    leave_decl_src(p->cc, previous);
    if (!bound || bound == from || bound->kind == TCS_ANY || bound->kind == TCS_ERROR) return 0;
    if (tc_sem_is_const(from)) bound = tc_sem_const(p->cc->sem, bound);
    scoped_frame frame = {from, to, kind, bridge->relation.user, bridge->method_depth, p->active};
    p->active = &frame;
    int result = tc_sem_prove(p->cc->sem, bound, to, kind, &bridge->relation);
    p->active = frame.previous;
    return result;
}

static int scoped_symbolic(void *user, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind) {
    tc_subtype_proof_bridge bridge = {{scoped_nominal, scoped_symbolic, user}, 0};
    return scoped_bound(user, from, to, kind, &bridge);
}

static int scoped_nominal(void *user, tc_sem *from, tc_sem *to) {
    scoped_proof *p = user;
    if (scoped_variant_decl(from) && scoped_variant_decl(to)) {
        if (to->ctor && !from->ctor) return 0;
        int considered = 0;
        int matched = scoped_variant_matches(p, from, to, NULL, &considered);
        if (matched < 0) p->unavailable = 1;
        return matched >= 0 && matched == considered;
    }
    if (!from || !to || from->kind != TCS_NOMINAL || to->kind != TCS_NOMINAL ||
        !from->decl || !to->decl || !decl_is((tc_decl *)to->decl, TC_T_INTERFACE) ||
        (!decl_is((tc_decl *)from->decl, TC_T_CLASS) && !decl_is((tc_decl *)from->decl, TC_T_INTERFACE))) return 0;
    tc_binds fb, ib;
    tc_binds_of_v(&fb, (tc_decl *)from->decl, from);
    tc_binds_of_v(&ib, (tc_decl *)to->decl, to);
    tc_subtype_source source = {scoped_method, scoped_type, scoped_bound, p};
    int result = tc_satisfies_iface_inst_scoped(p->cc->sem, p->caller,
        (tc_decl *)from->decl, fb.p, fb.n, (tc_decl *)to->decl, ib.p, ib.n, 1, &source);
    tc_binds_free(&fb); tc_binds_free(&ib);
    return result;
}

/* This proof supplies no literal conversions or recovery-type evidence. */
int prove_type_ctx(tc_check *cc, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind) {
    scoped_proof context = {.cc = cc, .caller = cc->scope,
        .global = cc->global_scope ? cc->global_scope : cc->scope, .source = tc_scope_cur_src()};
    tc_relation_proof proof = {scoped_nominal, scoped_symbolic, &context};
    int result = tc_sem_prove(cc->sem, from, to, kind, &proof);
    if (context.arena_ready) tc_arena_destroy(&context.temporary);
    return result;
}

int prove_iface_body_ctx(tc_check *cc, tc_sem *arg, tc_type *body,
                         tc_gbind *target_binds, int count,
                         tc_scope *required_scope, const char *required_source) {
    if (!arg || arg->kind != TCS_NOMINAL || !arg->decl || sem_is_builtin_decl(arg->decl) ||
        !body || body->kind != TC_T_INTERFACE) return 0;
    scoped_proof context = {.cc = cc, .caller = cc->scope,
        .global = cc->global_scope ? cc->global_scope : cc->scope, .source = tc_scope_cur_src(),
        .required_scope = required_scope, .required_source = required_source};
    tc_subtype_source source = {scoped_method, scoped_type, scoped_bound, &context};
    tc_binds binds;
    tc_binds_of_v(&binds, (tc_decl *)arg->decl, arg);
    int result = tc_satisfies_iface_body_inst_scoped(cc->sem, cc->scope,
        (tc_decl *)arg->decl, binds.p, binds.n, body, target_binds, count, &source);
    tc_binds_free(&binds);
    if (context.arena_ready) tc_arena_destroy(&context.temporary);
    return result;
}

/* Unavailable checked evidence is distinct from a proved incompatible instance. */
int prove_checked_type_readonly(tc_check *cc, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind) {
    if (!scoped_evidence_available(from, 1) || !scoped_evidence_available(to, 1)) return -1;
    scoped_proof context = {.cc = cc, .caller = cc->scope,
        .global = cc->global_scope ? cc->global_scope : cc->scope,
        .source = tc_scope_cur_src(), .readonly = 1};
    tc_relation_proof proof = {scoped_nominal, scoped_symbolic, &context};
    int result = tc_sem_prove(cc->sem, from, to, kind, &proof);
    if (context.arena_ready) tc_arena_destroy(&context.temporary);
    return result ? 1 : context.unavailable ? -1 : 0;
}

static tc_decl *scoped_variant_decl(tc_sem *type) {
    if (!type || type->kind != TCS_NOMINAL || !type->decl || sem_is_builtin_decl(type->decl)) return NULL;
    tc_decl *decl = (tc_decl *)type->decl;
    return decl_is(decl, TC_T_VARIANT) ? decl : NULL;
}

/* Only the active constructor's fields constrain the argument in a value join. */
static int scoped_variant_unused(scoped_proof *p, tc_sem *from, int index) {
    tc_decl *decl = scoped_variant_decl(from);
    if (!decl || !from->ctor || index < 0 || index >= from->nmembers || index >= decl->ngenerics) return 0;
    tc_vctor *ctor = NULL;
    for (int i = 0; i < decl->aliased->nctors; i++)
        if (name_eq(decl->aliased->ctors[i].name, decl->aliased->ctors[i].namelen,
                    from->ctor, from->ctorlen)) { ctor = &decl->aliased->ctors[i]; break; }
    if (!ctor) return 0;
    for (int i = 0; i < ctor->nparams; i++) {
        if (!ctor->params[i].type) return -1;
        tc_sem *field = scoped_type(p, decl, NULL, ctor->params[i].type);
        if (!scoped_evidence_available(field, 0)) return -1;
        if (sem_mentions_named(field, decl->generics[index].name, decl->generics[index].namelen, 0)) return 0;
    }
    return 1;
}

/* The active payload on either side fixes a used argument. If both tags omit
 * it, neither value supplies a type and the constructor keeps an empty slot. */
static tc_sem *join_variant_arguments(scoped_proof *proof, tc_sem *a, tc_sem *b,
                                      unsigned char **unused, const unsigned char *other) {
    tc_check *cc = proof->cc;
    tc_decl *decl = scoped_variant_decl(a);
    if (!decl || decl->ngenerics != a->nmembers || a->nmembers != b->nmembers) return P(cc, TCS_ERROR);
    int same = a->ctor && b->ctor && name_eq(a->ctor, a->ctorlen, b->ctor, b->ctorlen);
    unsigned char *prior = unused ? *unused : NULL, *open = NULL;
    /* After distinct tags widen, the type alone cannot distinguish an omitted
     * argument from a genuine never. A pre-existing whole variant pins every slot. */
    if (unused && !same && (a->ctor || prior) && (b->ctor || other))
        open = prior ? prior : tc_arena_alloc(cc->scratch, (size_t)a->nmembers);
    tc_sem *local[16], **args = a->nmembers <= 16 ? local :
        tc_arena_alloc(cc->scratch, (size_t)a->nmembers * sizeof(*args));
    for (int i = 0; i < a->nmembers; i++) {
        tc_sem *left = a->members[i], *right = b->members[i];
        int equal = same_type_ctx(cc, left, right);
        if (equal && !open) { args[i] = left; continue; }
        int unused_a = prior ? prior[i] : scoped_variant_unused(proof, a, i);
        int unused_b = other ? other[i] : scoped_variant_unused(proof, b, i);
        if (!equal && (unused_a <= 0 && unused_b <= 0)) return P(cc, TCS_ERROR);
        if (open) open[i] = unused_a > 0 && unused_b > 0;
        args[i] = equal || unused_a <= 0 ? left : unused_b <= 0 ? right : P(cc, TCS_NEVER);
    }
    if (unused) *unused = open;
    return tc_sem_vctor(cc->sem, decl, decl->name, decl->namelen, args, a->nmembers,
                        same ? a->ctor : NULL, same ? a->ctorlen : 0);
}

/* Scope can supply a parameter bound or the active payloads of two constructors.
 * Neither allows widening a type argument used in writable storage. */
tc_sem *join_more_types(tc_check *cc, tc_sem *a, tc_sem *b, unsigned char **unused, const unsigned char *other) {
    if (!a || !b) return P(cc, TCS_ERROR);
    tc_sem *left = a->kind == TCS_NULLABLE ? a->elem : a;
    tc_sem *right = b->kind == TCS_NULLABLE ? b->elem : b;
    tc_sem *result;
    if (left->kind == TCS_NOMINAL && right->kind == TCS_NOMINAL && left->decl == right->decl &&
        left->nmembers && (left->ctor || right->ctor || (unused && *unused) || other)) {
        scoped_proof proof = {.cc = cc, .caller = cc->scope,
            .global = cc->global_scope ? cc->global_scope : cc->scope, .source = tc_scope_cur_src()};
        result = join_variant_arguments(&proof, left, right, unused, other);
        if (proof.arena_ready) tc_arena_destroy(&proof.temporary);
        if (result->kind == TCS_ERROR && unused) *unused = NULL;
        if (tc_sem_is_const(left) || tc_sem_is_const(right)) result = tc_sem_const(cc->sem, result);
    } else {
        if (unused && b->kind != TCS_NEVER && b->kind != TCS_NULL) *unused = NULL;
        result = tc_sem_common(cc->sem, a, b);
        if (result->kind != TCS_ERROR) return result;
        if (left->kind == TCS_NAMED && prove_type_ctx(cc, left, right, TC_REL_CONVERSION_FREE)) result = right;
        else if (right->kind == TCS_NAMED && prove_type_ctx(cc, right, left, TC_REL_CONVERSION_FREE)) result = left;
    }
    return (left != a || right != b) && result->kind != TCS_ERROR ? tc_sem_nullable(cc->sem, result) : result;
}

tc_sem *join_types(tc_check *cc, tc_sem *a, tc_sem *b) {
    return join_more_types(cc, a, b, NULL, NULL);
}

static int scoped_variant_identity(scoped_proof *p, tc_sem *from, tc_sem *to, int *unavailable) {
    int previous = p->unavailable;
    p->unavailable = 0;
    tc_relation_proof proof = {scoped_nominal, scoped_symbolic, p};
    int fits = tc_sem_prove(p->cc->sem, from, to, TC_REL_IDENTITY, &proof);
    if (!fits && p->unavailable) *unavailable = 1;
    p->unavailable = previous;
    return fits;
}

/* Rows retain source constructor indexes; payload storage requires ordered identity. */
static int scoped_variant_matches(scoped_proof *p, tc_sem *from, tc_sem *to,
                                  unsigned char *rows, int *considered) {
    *considered = 0;
    tc_decl *fd = scoped_variant_decl(from), *td = scoped_variant_decl(to);
    if (!fd || !td || fd->aliased->nctors < 0 || td->aliased->nctors < 0 ||
        from->nmembers != fd->ngenerics || to->nmembers != td->ngenerics ||
        !scoped_evidence_available(from, p->readonly) || !scoped_evidence_available(to, p->readonly)) return -1;
    tc_type *fbody = fd->aliased, *tbody = td->aliased;
    if (rows) memset(rows, 0, (size_t)fbody->nctors);
    int previous_unavailable = p->unavailable;
    p->unavailable = 0;
    int arguments_fit = 1, unavailable = 0;
    /* A known tag can only expose its own payload, which the row proof checks below.
     * A whole variant still requires identical arguments for every alternative. */
    if (fd == td && !from->ctor) for (int i = 0; i < from->nmembers; i++) {
        if (from->members[i] == to->members[i]) continue;
        if (!scoped_variant_identity(p, from->members[i], to->members[i], &unavailable)) {
            arguments_fit = 0; break;
        }
    }
    tc_binds fb, tb;
    tc_binds_of_v(&fb, fd, from); tc_binds_of_v(&tb, td, to);
    int matched = 0;
    for (int fi = 0; fi < fbody->nctors; fi++) {
        tc_vctor *fc = &fbody->ctors[fi];
        if (from->ctor && !name_eq(from->ctor, from->ctorlen, fc->name, fc->namelen)) continue;
        (*considered)++;
        if (!arguments_fit || (tc_sem_is_const(from) && !tc_sem_is_const(to)) ||
            (to->ctor && !name_eq(to->ctor, to->ctorlen, fc->name, fc->namelen))) continue;
        tc_vctor *target = NULL;
        for (int ti = 0; ti < tbody->nctors; ti++)
            if (name_eq(fc->name, fc->namelen, tbody->ctors[ti].name, tbody->ctors[ti].namelen)) {
                target = &tbody->ctors[ti]; break;
            }
        if (!target || target->nparams != fc->nparams) continue;
        int fits = 1;
        for (int i = 0; i < fc->nparams && fits; i++) {
            tc_field *fp = &fc->params[i], *tp = &target->params[i];
            if (!name_eq(fp->name, fp->namelen, tp->name, tp->namelen)) { fits = 0; break; }
            if (!fp->type || !tp->type) { unavailable = 1; fits = 0; break; }
            tc_sem *field = scoped_type(p, fd, NULL, fp->type);
            tc_sem *required = scoped_type(p, td, NULL, tp->type);
            if (field) field = tc_subst(p->cc->sem, field, fb.p, fb.n);
            if (required) required = tc_subst(p->cc->sem, required, tb.p, tb.n);
            if (!scoped_evidence_available(field, p->readonly) ||
                !scoped_evidence_available(required, p->readonly)) {
                unavailable = 1; fits = 0; break;
            }
            fits = scoped_variant_identity(p, field, required, &unavailable);
        }
        if (fits) { if (rows) rows[fi] = 1; matched++; }
    }
    tc_binds_free(&fb); tc_binds_free(&tb);
    p->unavailable = previous_unavailable;
    return unavailable || !*considered ? -1 : matched;
}

int prove_variant_rows_readonly(tc_check *cc, tc_sem *from, tc_sem *to, tc_variant_rows *rows) {
    if (!rows) return -1;
    *rows = (tc_variant_rows){0};
    tc_decl *decl = scoped_variant_decl(from);
    if (!decl || decl->aliased->nctors < 0) return -1;
    rows->count = decl->aliased->nctors;
    rows->matches = calloc(rows->count ? (size_t)rows->count : 1, sizeof(*rows->matches));
    if (!rows->matches) abort();
    scoped_proof context = {.cc = cc, .caller = cc->scope,
        .global = cc->global_scope ? cc->global_scope : cc->scope,
        .source = tc_scope_cur_src(), .readonly = 1};
    int result = scoped_variant_matches(&context, from, to, rows->matches, &rows->considered);
    if (context.arena_ready) tc_arena_destroy(&context.temporary);
    if (result < 0) { free(rows->matches); *rows = (tc_variant_rows){0}; }
    return result;
}

/* does the class `csem` satisfy the interface `isem`, declared or structurally, each side's generic
 * arguments applied (`Plain<uint>` against `Holder<uint>`) */
static int class_satisfies(tc_check *cc, tc_sem *csem, tc_sem *isem) {
    return prove_type_ctx(cc, csem, isem, TC_REL_CONVERSION_FREE);
}

/* an interface `a`'s class declares (its arguments applied) that `b` satisfies too */
static tc_sem *declared_iface_both(tc_check *cc, tc_sem *a, tc_sem *b) {
    tc_decl *da = (tc_decl *)a->decl;
    tc_binds ab; tc_binds_of_v(&ab, da, a);
    tc_sem *found = NULL;
    for (int i = 0; i < da->aliased->nsupers && !found; i++) {
        tc_sem *ss = lower_decl_type(cc, da, da->aliased->supers[i]);
        if (!ss || ss->kind != TCS_NOMINAL || !decl_is((tc_decl *)ss->decl, TC_T_INTERFACE)) continue;
        if (ab.n > 0) ss = tc_subst(cc->sem, ss, ab.p, ab.n);
        if (!ss || tc_sem_contains_named(ss)) continue;
        if (class_satisfies(cc, b, ss)) found = ss;
    }
    tc_binds_free(&ab);
    return found;
}

/* Every callable method a class or interface offers, with the decl that declares it: its own body,
 * then the impl bundles it reuses (a class) or the interfaces it extends (an interface). A class's
 * declared interfaces only declare. Static, `local` and `init` methods are left out. */
typedef struct { tc_method *me; tc_decl *owner; } named_method;
static void collect_methods(tc_check *cc, tc_decl *home, tc_decl *d, named_method *out, int *n, int cap, int depth) {
    if (!d || d->kind != TC_D_TYPE || !d->aliased || depth > 8) return;
    tc_type *b = d->aliased;
    if (b->kind != TC_T_CLASS && b->kind != TC_T_INTERFACE && b->kind != TC_T_IMPL) return;
    for (int i = 0; i < b->nmethods && *n < cap; i++) {
        tc_method *me = &b->methods[i];
        if (!me->name || me->is_static || me->is_local || name_eq(me->name, me->namelen, "init", 4)) continue;
        out[*n].me = me; out[*n].owner = d; (*n)++;
    }
    for (int i = 0; i < b->nsupers && *n < cap; i++) {
        tc_sem *s = lower_decl_type(cc, d, b->supers[i]);
        if (!s || s->kind != TCS_NOMINAL || !s->decl) continue;
        tc_decl *sd = (tc_decl *)s->decl;
        if (b->kind == TC_T_CLASS && decl_is(sd, TC_T_INTERFACE)) continue;
        if (sd->ngenerics > 0) continue;                 /* a generic super's methods need substitution: not combined */
        if (sd->src_path != home->src_path || sd->parent_ns != home->parent_ns) continue;   /* its types would read in the wrong scope */
        collect_methods(cc, home, sd, out, n, cap, depth + 1);
    }
}

typedef struct {
    const tc_decl *a, *b;
    size_t child[4];
    unsigned stage, result;
} origin_pair;

typedef struct {
    origin_pair *pairs;
    size_t count, capacity, *slots, nslots;
} origin_memo;

static size_t origin_hash(const tc_decl *a, const tc_decl *b) {
    uintptr_t x = (uintptr_t)a >> 4, y = (uintptr_t)b >> 4;
    return (size_t)(x ^ (y + (x << 6) + (x >> 2)));
}

static size_t origin_pair_index(origin_memo *m, const tc_decl *a, const tc_decl *b) {
    if ((uintptr_t)a > (uintptr_t)b) { const tc_decl *swap = a; a = b; b = swap; }
    if (!m->nslots || m->count + 1 >= m->nslots / 2) {
        size_t n = m->nslots ? m->nslots * 2 : 32;
        if (n < m->nslots || n > SIZE_MAX / sizeof(size_t)) abort();
        size_t *slots = calloc(n, sizeof(*slots));
        if (!slots) abort();
        for (size_t i = 0; i < m->count; i++) {
            size_t k = origin_hash(m->pairs[i].a, m->pairs[i].b) & (n - 1);
            while (slots[k]) k = (k + 1) & (n - 1);
            slots[k] = i + 1;
        }
        free(m->slots);
        m->slots = slots; m->nslots = n;
    }
    size_t slot = origin_hash(a, b) & (m->nslots - 1);
    while (m->slots[slot]) {
        size_t i = m->slots[slot] - 1;
        if (m->pairs[i].a == a && m->pairs[i].b == b) return i;
        slot = (slot + 1) & (m->nslots - 1);
    }
    if (m->count == m->capacity) {
        size_t capacity = m->capacity ? m->capacity * 2 : 16;
        if (capacity < m->capacity || capacity > SIZE_MAX / sizeof(*m->pairs)) abort();
        origin_pair *pairs = realloc(m->pairs, capacity * sizeof(*pairs));
        if (!pairs) abort();
        m->pairs = pairs; m->capacity = capacity;
    }
    size_t i = m->count++;
    m->pairs[i] = (origin_pair){ .a = a, .b = b };
    if (a == b || !a || !b || !a->common_origin || !b->common_origin) {
        m->pairs[i].stage = 6;
        m->pairs[i].result = a == b;
    }
    m->slots[slot] = i + 1;
    return i;
}

/* Source pairs are unordered, but grouping is retained; real declarations use identity. */
static int common_origins_equal(const tc_decl *a, const tc_decl *b) {
    if (a == b) return 1;
    if (!a || !b || !a->common_origin || !b->common_origin) return 0;
    origin_memo memo = {0};
    size_t root = origin_pair_index(&memo, a, b);
    size_t depth = 1, capacity = 16;
    size_t *stack = malloc(capacity * sizeof(*stack));
    if (!stack) abort();
    stack[0] = root;
    int cycle = 0;
    while (depth && !cycle) {
        size_t i = stack[depth - 1];
        origin_pair *pair = &memo.pairs[i];
        if (pair->stage == 6) { depth--; continue; }
        if (!pair->stage) {
            const tc_sem_iface *x = pair->a->common_origin, *y = pair->b->common_origin;
            const tc_decl *left[4] = { x->a, x->b, x->a, x->b };
            const tc_decl *right[4] = { y->a, y->b, y->b, y->a };
            for (int j = 0; j < 4; j++) {
                size_t child = origin_pair_index(&memo, left[j], right[j]);
                memo.pairs[i].child[j] = child;
            }
            memo.pairs[i].stage = 1;
            pair = &memo.pairs[i];
        }
        if (pair->stage == 5) {
            pair->result = (memo.pairs[pair->child[0]].result && memo.pairs[pair->child[1]].result) ||
                           (memo.pairs[pair->child[2]].result && memo.pairs[pair->child[3]].result);
            pair->stage = 6;
            continue;
        }
        size_t child = pair->child[pair->stage - 1];
        if (memo.pairs[child].stage == 6) { pair->stage++; continue; }
        if (memo.pairs[child].stage) { cycle = 1; break; }
        if (depth == capacity) {
            size_t next = capacity * 2;
            if (next < capacity || next > SIZE_MAX / sizeof(*stack)) abort();
            size_t *grown = realloc(stack, next * sizeof(*stack));
            if (!grown) abort();
            stack = grown; capacity = next;
        }
        stack[depth++] = child;
    }
    int result = !cycle && memo.pairs[root].result;
    free(stack); free(memo.pairs); free(memo.slots);
    return result;
}

/* the same callable contract on both sides: parameter types, mutability and result identical, each
 * side's types read in its own declaration's scope; the result may be inferred (`fn size() = 1`).
 * Returns the result sem, or NULL. */
static tc_sem *methods_agree(tc_check *cc, const named_method *a, const named_method *b) {
    tc_method *ma = a->me, *mb = b->me;
    if (ma->nparams != mb->nparams || ma->ngenerics || mb->ngenerics) return NULL;
    for (int p = 0; p < ma->nparams; p++) {
        if (!ma->params[p].type || !mb->params[p].type) return NULL;
        tc_sem *pa = lower_decl_type(cc, a->owner, ma->params[p].type);
        tc_sem *pb = lower_decl_type(cc, b->owner, mb->params[p].type);
        if (!pa || !pb || pa != pb || pa->kind == TCS_ERROR || pa->kind == TCS_ANY) return NULL;
    }
    tc_sem *ra = infer_method_ret(cc, a->owner, ma), *rb = infer_method_ret(cc, b->owner, mb);
    if (!ra || !rb || ra->kind == TCS_ERROR || ra->kind == TCS_ANY) return NULL;
    if (ra == rb) return ra;
    /* two provisional common interfaces of one pair (a result inferred while the pair was being
     * joined, on each side) are one contract when their exact source origins agree. */
    if (ra->kind == TCS_NOMINAL && rb->kind == TCS_NOMINAL && ra->decl && rb->decl) {
        const tc_decl *da = (const tc_decl *)ra->decl, *db = (const tc_decl *)rb->decl;
        if (decl_is(da, TC_T_INTERFACE) && decl_is(db, TC_T_INTERFACE) &&
            common_origins_equal(da, db)) return ra;
    }
    return NULL;
}

static int contract_part_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* The requirements of an inferred interface as one text: order of methods does not count, and
 * interned types stand for themselves. Two inferred interfaces with one text are one type. */
static const char *common_contract(tc_check *cc, tc_decl *owner, const tc_method *ms, int n) {
    char **parts = malloc(sizeof(*parts) * (size_t)n);
    if (!parts) abort();
    size_t total = 1;
    for (int i = 0; i < n; i++) {
        const tc_method *m = &ms[i];
        size_t cap = (size_t)m->namelen + 64 + 32 * (size_t)m->nparams, used = 0;
        for (int a = 0; a < m->nalts; a++) cap += (size_t)m->alts[a].namelen + 1;
        char *w = malloc(cap);
        if (!w) abort();
        used += (size_t)snprintf(w, cap, "%d%d %.*s", m->is_pure, m->flows_self, m->namelen, m->name);
        for (int a = 0; a < m->nalts; a++)
            used += (size_t)snprintf(w + used, cap - used, "|%.*s", m->alts[a].namelen, m->alts[a].name);
        for (int p = 0; p < m->nparams; p++)
            used += (size_t)snprintf(w + used, cap - used, " %d%d:%p", m->params[p].is_mut, m->params[p].flows, (void *)lower_decl_type(cc, owner, m->params[p].type));
        snprintf(w + used, cap - used, " -> %d:%p", m->ret && m->ret->returns_new, m->sem_ret);
        parts[i] = w;
        total += strlen(w) + 1;
    }
    qsort(parts, (size_t)n, sizeof(*parts), contract_part_cmp);
    char *text = (char *)tc_arena_alloc(cc->sem->arena, total), *out = text;
    for (int i = 0; i < n; i++) {
        size_t len = strlen(parts[i]);
        memcpy(out, parts[i], len); out += len; *out++ = ';';
        free(parts[i]);
    }
    *out = 0;
    free(parts);
    return text;
}

/* The inferred structural interface of two classes/interfaces: their shared callable methods with
 * identical contracts (spec §3.4.4 rule 6). One synthetic decl per unordered pair, interned on the
 * sem context; NULL (also interned) when the pair shares no method — never an empty interface. */
static tc_sem *synth_common_iface(tc_check *cc, tc_decl *da, tc_decl *db) {
    tc_sem_ctx *c = cc->sem;
    const tc_decl *k1 = da < db ? da : db, *k2 = da < db ? db : da;
    tc_decl *d = NULL; int found = 0;
    tc_mutex_lock(&c->lock);
    for (size_t i = 0; i < c->nifaces && !found; i++) {
        tc_sem_iface *e = (tc_sem_iface *)c->ifaces[i];
        if (e->a == k1 && e->b == k2) { d = (tc_decl *)e->decl; found = 1; }
    }
    tc_mutex_unlock(&c->lock);
    if (found) return d ? tc_sem_nominal(c, d, d->name, d->namelen) : NULL;
    tc_type *ta = da->aliased;
    named_method ms_a[128], ms_b[128]; int na = 0, nb = 0;
    collect_methods(cc, da, da, ms_a, &na, 128, 0);
    collect_methods(cc, db, db, ms_b, &nb, 128, 0);
    tc_method *shared = (tc_method *)tc_arena_alloc(c->arena, sizeof(tc_method) * (size_t)(na > 0 ? na : 1));
    int n = 0;
    int sav_prov = tl_provisional; tl_provisional = 0;   /* a result still being inferred makes this pair provisional */
    for (int i = 0; i < na; i++) {
        tc_method *ma = ms_a[i].me;
        for (int j = 0; j < nb; j++) {
            tc_method *mb = ms_b[j].me;
            if (!name_eq(ma->name, ma->namelen, mb->name, mb->namelen)) continue;
            tc_sem *rs = methods_agree(cc, &ms_a[i], &ms_b[j]);
            if (!rs) continue;
            shared[n] = *ma;
            shared[n].body_expr = NULL; shared[n].body_block = NULL; shared[n].sem_ret = rs; shared[n].inferring = 0;
            shared[n].exit_flow = NULL; shared[n].end_flow = NULL; shared[n].field_refs = NULL; shared[n].nfield_refs = 0;
            shared[n].is_pure = ma->is_pure && mb->is_pure;
            shared[n].flows_self = ma->flows_self || mb->flows_self;
            if (ma->ret && ma->ret->returns_new && (!mb->ret || !mb->ret->returns_new)) {
                shared[n].ret = tc_arena_alloc(c->arena, sizeof(tc_type));
                *shared[n].ret = *ma->ret;
                shared[n].ret->returns_new = 0;
            }
            if (ma->nparams) {                                /* mutation permission enough for either body */
                shared[n].params = (tc_param *)tc_arena_alloc(c->arena, sizeof(tc_param) * (size_t)ma->nparams);
                memcpy(shared[n].params, ma->params, sizeof(tc_param) * (size_t)ma->nparams);
                for (int p = 0; p < ma->nparams; p++) {
                    shared[n].params[p].is_mut |= mb->params[p].is_mut;
                    shared[n].params[p].flows |= mb->params[p].flows;
                }
            }
            n++; break;
        }
    }
    if (n > 0) {
        tc_type *it = (tc_type *)tc_arena_alloc(c->arena, sizeof(tc_type));
        memset(it, 0, sizeof(*it));
        it->kind = TC_T_INTERFACE; it->methods = shared; it->nmethods = n; it->line = ta->line; it->col = ta->col;
        int first_a = da->namelen < db->namelen ? memcmp(da->name, db->name, (size_t)da->namelen) <= 0
                                                : memcmp(da->name, db->name, (size_t)db->namelen) < 0;   /* a stable name: by name, not by address */
        const tc_decl *n1 = first_a ? da : db, *n2 = first_a ? db : da;
        size_t len = (size_t)n1->namelen + (size_t)n2->namelen + 10;
        char *name = (char *)tc_arena_alloc(c->arena, len + 1);
        int nl = snprintf(name, len + 1, "common(%.*s, %.*s)", n1->namelen, n1->name, n2->namelen, n2->name);
        d = (tc_decl *)tc_arena_alloc(c->arena, sizeof(tc_decl));
        memset(d, 0, sizeof(*d));
        d->kind = TC_D_TYPE; d->name = name; d->namelen = nl; d->aliased = it; d->line = da->line; d->col = da->col;
        d->src_path = da->src_path; d->parent_ns = da->parent_ns;   /* the copied methods' types read as `da` reads them */
    }
    int provisional = tl_provisional; tl_provisional = sav_prov || provisional;
    tc_sem_iface *e = (tc_sem_iface *)tc_arena_alloc(c->arena, sizeof(tc_sem_iface));
    e->a = k1; e->b = k2; e->decl = d; e->contract = NULL;
    if (d) d->common_origin = e;
    if (provisional) return d ? tc_sem_nominal(c, d, d->name, d->namelen) : NULL;
    if (d) e->contract = common_contract(cc, d, d->aliased->methods, n);
    tc_mutex_lock(&c->lock);
    for (size_t i = 0; i < c->nifaces; i++) {            /* another thread interned the pair meanwhile: use its decl */
        tc_sem_iface *o = (tc_sem_iface *)c->ifaces[i];
        if (o->a == k1 && o->b == k2) { d = (tc_decl *)o->decl; e = NULL; break; }
    }
    if (e) {
        if (c->nifaces == c->ifaces_cap) {
            c->ifaces_cap = c->ifaces_cap ? c->ifaces_cap * 2 : 8;
            c->ifaces = realloc(c->ifaces, sizeof(void *) * c->ifaces_cap);
        }
        c->ifaces[c->nifaces++] = e;
    }
    tc_mutex_unlock(&c->lock);
    return d ? tc_sem_nominal(c, d, d->name, d->namelen) : NULL;
}

/* Two DISTINCT class/interface nominals have no direct LUB. Their common type (spec §3.4.4 rule 6),
 * the same whichever side is written first: an interface one side is and the other satisfies; an
 * interface either class declares that the other satisfies; else the inferred structural interface
 * of their shared methods. NULL when there is none. Generic instantiations are not combined. */
static tc_sem *class_iface_lub_plain(tc_check *cc, tc_sem *a, tc_sem *b) {
    if (!a || !b || a->kind != TCS_NOMINAL || b->kind != TCS_NOMINAL) return NULL;
    tc_decl *da = (tc_decl *)a->decl, *db = (tc_decl *)b->decl;
    if (!da || !db || da == db) return NULL;
    int ia = decl_is(da, TC_T_INTERFACE), ib = decl_is(db, TC_T_INTERFACE);
    int ca = decl_is(da, TC_T_CLASS), cb = decl_is(db, TC_T_CLASS);
    if (ia && cb && class_satisfies(cc, b, a)) return a;
    if (ib && ca && class_satisfies(cc, a, b)) return b;
    if (ia && ib) {                                       /* an interface and one it extends */
        if (tc_nominal_implements(cc->sem, cc->scope, da, b)) return b;
        if (tc_nominal_implements(cc->sem, cc->scope, db, a)) return a;
    }
    if (!(ca || ia) || !(cb || ib)) return NULL;
    if (ca && cb) {
        tc_sem *s = declared_iface_both(cc, a, b); if (s) return s;
        s = declared_iface_both(cc, b, a); if (s) return s;
    }
    if (da->ngenerics || db->ngenerics || a->nmembers || b->nmembers) return NULL;   /* no synthetic interface over instantiations */
    return synth_common_iface(cc, da, db);
}

tc_sem *class_iface_lub(tc_check *cc, tc_sem *a, tc_sem *b) {
    if (!a || !b) return NULL;
    int readonly = tc_sem_is_const(a) || tc_sem_is_const(b);
    tc_sem *result = class_iface_lub_plain(cc, tc_sem_unqual(cc->sem, a), tc_sem_unqual(cc->sem, b));
    return result && readonly ? tc_sem_const(cc->sem, result) : result;
}

/* class_iface_lub through a nullable on either side: `dog?` with `cat` is `common(Cat, Dog)?` */
/* Two function values with one parameter list whose results join only through a class or interface
 * (spec §3.4.4 rule 7): the inferred signature, with the mutation permission either one needs. */
static tc_sem *join_functions(tc_check *cc, tc_sem *a, tc_sem *b) {
    if (a->nmembers != b->nmembers || a->flag != b->flag || a->nmembers > 64) return NULL;
    uint8_t permissions[64];
    for (int i = 0; i < a->nmembers; i++) {
        if (a->members[i] != b->members[i]) return NULL;
        permissions[i] = tc_sem_permissions(a, i) | tc_sem_permissions(b, i);
    }
    tc_sem *result = join_nominals(cc, a->elem, b->elem);
    if (!result) return NULL;
    return tc_sem_function_effects(cc->sem, a->members, a->nmembers, result, a->flag, permissions, -1, NULL,
                                   tc_sem_returns_new(a) && tc_sem_returns_new(b));
}

tc_sem *join_nominals(tc_check *cc, tc_sem *a, tc_sem *b) {
    if (!a || !b) return NULL;
    int na = a->kind == TCS_NULLABLE, nb = b->kind == TCS_NULLABLE;
    tc_sem *pa = na ? a->elem : a, *pb = nb ? b->elem : b;
    tc_sem *ci = pa->kind == TCS_FUNCTION && pb->kind == TCS_FUNCTION ? join_functions(cc, pa, pb) : class_iface_lub(cc, pa, pb);
    if (!ci) return NULL;
    return (na || nb) ? tc_sem_nullable(cc->sem, ci) : ci;
}

/* Type-level assignability when the TARGET is nominal: a declared or structurally-satisfied interface, a class
 * against its supertypes, an alias, a generic instantiation, or `string` into a string-enum. Answers 1 / 0, or
 * ACTX_FALLTHROUGH when the nominal rules do not decide and the shape rules must run. */
static int assignable_to_nominal(tc_check *cc, tc_expr *e, tc_sem *ff, tc_sem *tt) {
    if (tt->kind == TCS_NOMINAL) {
        tc_decl *td = (tc_decl *)tt->decl;
        if (ff->kind == TCS_NOMINAL && decl_is(td, TC_T_INTERFACE) &&
            prove_type_ctx(cc, ff, tt, TC_REL_CONVERSION_FREE)) return 1;
        /* A *generic* interface target used to be accepted UNCONDITIONALLY here, on the grounds
         * that instantiated satisfaction "isn't fully checkable" at this point. It is now — the
         * instantiated check above substitutes both sides — and the blanket accept was a wholesale
         * bypass of class→interface conformance: a class with the wrong method name, the wrong
         * arity, or no methods at all satisfied any generic interface, and `Reader<int>` passed as
         * `Reader<string>` segfaulted. Reaching here means the class genuinely does not conform. */
        if (ff->kind == TCS_NOMINAL && tt->nmembers > 0 &&
            td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_INTERFACE) {
            tc_decl *fd = (tc_decl *)ff->decl;   /* when the class satisfies the interface's SHAPE but their concrete
                                                  * instantiations conflict positionally (`Array<string>` is a
                                                  * `Container<string>`, not a `Container<uint>`), name the argument → TCE30001 */
            if (fd && fd->kind == TC_D_TYPE && ff->nmembers == tt->nmembers &&
                tc_satisfies_iface(cc->sem, cc->scope, fd, td))
                for (int i = 0; i < ff->nmembers; i++) {
                    tc_sem *fa = ff->members[i], *ta = tt->members[i];
                    if (fa->kind != TCS_NAMED && ta->kind != TCS_NAMED && fa->kind != TCS_ANY && ta->kind != TCS_ANY &&
                        !tc_sem_assignable(cc->sem, fa, ta) && !tc_sem_assignable(cc->sem, ta, fa))
                        { if (e) diag(cc, e, TC_RULE_TYPE_MISMATCH, "generic argument %d is not assignable to the interface's", i + 1); return 0; }
                }
            return 0;
        }
        if (scoped_variant_decl(ff) && scoped_variant_decl(tt)) {
            if (tt->ctor && !ff->ctor) return 0;
            scoped_proof context = {.cc = cc, .caller = cc->scope,
                .global = cc->global_scope ? cc->global_scope : cc->scope, .source = tc_scope_cur_src()};
            int considered = 0;
            int matched = scoped_variant_matches(&context, ff, tt, NULL, &considered);
            if (context.arena_ready) tc_arena_destroy(&context.temporary);
            return matched >= 0 && matched == considered;
        }
        if (ff->kind == TCS_STRING && tc_is_strenum_decl(td)) return 1;   /* string → string-enum */
    }
    return ACTX_FALLTHROUGH;
}

/* The second half of the assignability rule: CONTEXTUAL typing, where the answer depends on the SHAPE of the
 * expression rather than on its type alone — a lambda against a function target, a variant-constructor call
 * against a same-variant target, an array / struct / tuple literal adapting element- or field-wise, and a bare
 * numeric literal adapting to any numeric target. Reached only after the type-level rules said no. */
static int assignable_by_shape(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *ff, tc_sem *tt) {
    if (!e) return 0;
    /* a lambda is contextually typed: it conforms to a function (or fn-alias
     * nominal) target without strict structural fn-equality */
    if (e->kind == TC_E_LAMBDA) {
        if (tt->kind == TCS_FUNCTION) {
            if (ff->kind != TCS_FUNCTION) return 0;
            tc_sem *boolean = P(cc, TCS_BOOL);
            tc_sem *actual = tc_sem_function_rebuild(cc->sem, ff, ff->members, boolean, ff->flag);
            tc_sem *expected = tc_sem_function_rebuild(cc->sem, tt, tt->members, boolean, tt->flag);
            /* Context adapts a fresh result, never the input permissions or guard proposition. */
            if (!prove_type_ctx(cc, actual, expected, TC_REL_CONVERSION_FREE)) return 0;
            if (e->type && !prove_type_ctx(cc, ff, tt, TC_REL_CONVERSION_FREE)) {
                diag(cc, e, TC_RULE_TYPE_MISMATCH, "lambda return type does not match the expected function type");
                return 0;
            }
            /* the lambda's return must fit the target's; a bare literal body adapts */
            const tc_decl *result_decl = ff->kind == TCS_FUNCTION && ff->elem && ff->elem->kind == TCS_NOMINAL
                                      ? (const tc_decl *)ff->elem->decl : NULL;
            if (ff->kind == TCS_FUNCTION && ff->elem && tt->elem && tt->elem->kind != TCS_ANY &&
                (tt->elem->kind != TCS_NAMED || names_scope_param(cc, tt->elem, 0)) &&
                !prove_type_ctx(cc, ff->elem, tt->elem, TC_REL_CONVERSION_FREE) &&
                num_literal_join(e->a, ff->elem, NULL, tt->elem) != tt->elem) {
                int variant_ok = result_decl && result_decl->kind == TC_D_TYPE && result_decl->aliased &&
                    result_decl->aliased->kind == TC_T_VARIANT && tt->elem->kind == TCS_NOMINAL &&
                    ff->elem->decl == tt->elem->decl;
                if (variant_ok) {
                    variant_ok = e->a ? assignable_ctx(cc, e->a, ff->elem, tt->elem) :
                        e->block && stmt_has_return(e->block) && do_returns_adapt(cc, e->block, tt->elem);
                }
                if (!variant_ok) {
                    diag(cc, e, TC_RULE_TYPE_MISMATCH, "lambda return type does not match the expected function type");
                    return 0;
                }
            }
        }
        return tt->kind == TCS_FUNCTION || sem_decl_is(tt, TC_T_FN) || tt->kind == TCS_NAMED || tt->kind == TCS_ANY;
    }
    /* a variant-constructor call is contextually typed to a same-variant target: its
     * literal args + partial (`never`) inference adapt to the expected type args. When the
     * target's generic args are *concrete*, the ctor args must fit the substituted param types
     * (`Option.Some({x:1})` into `Option<string>` is a mismatch). */
    if (ff->kind == TCS_NOMINAL && tt->kind == TCS_NOMINAL && ff->decl == tt->decl &&
        variant_constructor_contextual(cc, e, ff, tt)) {
        tc_decl *vd = (tc_decl *)tt->decl;
        if (vd && vd->kind == TC_D_TYPE && vd->aliased && vd->aliased->kind == TC_T_VARIANT && tt->nmembers > 0) {
            int nb = vd->ngenerics;
            if (tt->nmembers != nb) return 0;
            tc_gbind local[16], *gb = nb <= 16 ? local
                : tc_arena_alloc(cc->scratch, (size_t)nb * sizeof(*gb));
            for (int g = 0; g < nb; g++)
                gb[g] = (tc_gbind){vd->generics[g].name, vd->generics[g].namelen, tt->members[g]};
            tc_scope *home = tc_scope_new(cc->scratch, decl_home_scope(cc, vd));
            for (int g = 0; g < vd->ngenerics; g++)
                tc_scope_add(home, TC_SYM_GENERIC, vd->generics[g].name, vd->generics[g].namelen, NULL);
            for (int ci = 0; ci < vd->aliased->nctors; ci++) {
                if (!name_eq(vd->aliased->ctors[ci].name, vd->aliased->ctors[ci].namelen, e->a->name, e->a->namelen)) continue;
                tc_vctor *ct = &vd->aliased->ctors[ci];
                for (int pi = 0; pi < ct->nparams && pi < e->nlist; pi++) {
                    if (!ct->params[pi].type) continue;
                    const char *previous = enter_decl_src(cc, vd);
                    tc_sem *pt = tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, home, ct->params[pi].type), gb, nb);
                    leave_decl_src(cc, previous);
                    if (!assignable_ctx(cc, e->list[pi], type_of(cc, e->list[pi]), pt)) return 0;
                }
                return 1;
            }
        }
    }
    /* a generic nominal that aliases an array/tuple (`List<T> = T[]`) or another nominal
     * (`NestedResult<T> = Result<Result<T,string>,string>`) — expand (substituting its
     * generics) and retry, so `[1]` fits `List<int>` and `Result.Ok(…)` fits `NestedResult<int>` */
    if (tt->kind == TCS_NOMINAL) {
        tc_decl *nd = (tc_decl *)tt->decl;
        if (nd && nd->kind == TC_D_TYPE && nd->aliased &&
            (nd->aliased->kind == TC_T_ARRAY || nd->aliased->kind == TC_T_TUPLE ||
             nd->aliased->kind == TC_T_NAME || nd->aliased->kind == TC_T_FN)) {
            tc_gbind ab[16]; int anb = nd->ngenerics > 16 ? 16 : nd->ngenerics;
            for (int g = 0; g < anb; g++) { ab[g].name = nd->generics[g].name; ab[g].len = nd->generics[g].namelen; ab[g].type = (g < tt->nmembers) ? tt->members[g] : NULL; }
            tc_sem *ex = tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, cc->scope, nd->aliased), ab, anb);
            if (tc_sem_is_const(tt)) ex = tc_sem_const(cc->sem, ex);
            if (ex->kind != TCS_NOMINAL) return assignable_ctx(cc, e, from, ex);
            if (ex->kind == TCS_NOMINAL && ex->decl != tt->decl) return assignable_ctx(cc, e, from, ex);  /* alias → another nominal */
        }
    }
    /* an array literal adapts element-wise to an array target (`[]`→any T[]; int
     * literals inside adapt to the element type) */
    if (e->kind == TC_E_ARRAY && tt->kind == TCS_ARRAY) {
        tc_sem *element = tc_sem_is_const(tt) ? tc_sem_const(cc->sem, tt->elem) : tt->elem;
        for (int i = 0; i < e->nlist; i++) {
            tc_expr *el = e->list[i];
            tc_sem *t = type_of(cc, el);
            if (el->kind == TC_E_UNARY && el->op == TC_TOK_ELLIPSIS && t->kind == TCS_ARRAY) {
                if (!assignable_ctx(cc, NULL, read_through(cc, t, t->elem), element)) return 0;
            } else if (!assignable_ctx(cc, el, t, element)) return 0;
        }
        return 1;
    }
    /* a named struct literal adapts field-wise to a struct target (literals in fields
     * take the target field's type, e.g. `{x: 1}` into `{x: uint}`) */
    if (e->kind == TC_E_STRUCT && e->fnames && tt->kind == TCS_STRUCT) {
        for (int i = 0; i < e->nlist; i++) {
            if (!e->fnames[i]) continue;                /* a spread — leave it */
            int known = 0;
            for (int j = 0; j < tt->nmembers && !known; j++)
                if (name_eq(tt->fnames[j], tt->fnamelens[j], e->fnames[i], e->fnamelens[i])) {
                    if (!spread_override_fault(cc, e, i) && !assignable_ctx(cc, e->list[i], type_of(cc, e->list[i]), tt->members[j])) return 0;
                    known = 1;
                }
            if (!known) return 0;
        }
        return literal_spreads_fit(cc, e, tt);
    }
    /* a named struct literal adapts to a *nominal* (generic) struct target — `{x: 1.0f}` into
     * `Vec2<f32>`: check each field against the struct decl's field type, generics substituted */
    if (e->kind == TC_E_STRUCT && e->fnames && tt->kind == TCS_NOMINAL) {
        tc_decl *td = (tc_decl *)tt->decl;
        if (td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_STRUCT) {
            tc_type *sb = td->aliased;
            tc_gbind binds[16]; int nb = td->ngenerics > 16 ? 16 : td->ngenerics;
            for (int g = 0; g < nb; g++) {
                binds[g].name = td->generics[g].name; binds[g].len = td->generics[g].namelen;
                binds[g].type = (g < tt->nmembers) ? tt->members[g] : NULL;
            }
            for (int i = 0; i < e->nlist; i++) {
                if (!e->fnames[i]) continue;
                int known = 0;
                for (int j = 0; j < sb->nfields && !known; j++)
                    if (name_eq(sb->fields[j].name, sb->fields[j].namelen, e->fnames[i], e->fnamelens[i])) {
                        tc_sem *ft = tc_subst(cc->sem, lower_decl_type(cc, td, sb->fields[j].type), binds, nb);
                        if (!spread_override_fault(cc, e, i) && !assignable_ctx(cc, e->list[i], type_of(cc, e->list[i]), ft)) return 0;
                        known = 1;
                    }
                if (!known) return 0;
            }
            tc_sem *fields = tc_lower_struct_instance(cc->sem, tt);
            if (fields) return literal_spreads_fit(cc, e, fields);
            int spread = 0;
            for (int i = 0; i < e->nlist; i++) spread |= !e->fnames[i];
            for (int j = 0; j < sb->nfields && !spread; j++) {
                int found = 0;
                for (int i = 0; i < e->nlist && !found; i++)
                    found = name_eq(sb->fields[j].name, sb->fields[j].namelen, e->fnames[i], e->fnamelens[i]);
                if (!found) return 0;
            }
            return 1;
        }
    }
    /* a tuple literal adapts element-wise to a tuple target */
    if (e->kind == TC_E_TUPLE && tt->kind == TCS_TUPLE && e->nlist == tt->nmembers) {
        for (int i = 0; i < e->nlist; i++)
            if (!assignable_ctx(cc, e->list[i], type_of(cc, e->list[i]), tt->members[i])) return 0;
        return 1;
    }
    if (is_num(tt->kind)) {                                             /* numeric literal contextual typing */
        tc_expr *x = e;
        if (x->kind == TC_E_UNARY && (x->op == TC_TOK_MINUS || x->op == TC_TOK_PLUS)) x = x->a;
        if (x->kind == TC_E_INT)                                       /* bare int → any numeric; suffixes per int_literal_fits */
            return x->tok.num_suffix == 0 || int_literal_fits(e, tt->kind);
        if (x->kind == TC_E_FLOAT || x->kind == TC_E_DOUBLE)           /* bare float literal → either float; `1.5f` is f32 */
            return x->tok.num_suffix == 0 ? (tt->kind == TCS_F32 || tt->kind == TCS_F64) : tt->kind == TCS_F32;
    }
    return 0;
}

/* Assignability that accounts for contextual typing of numeric literals: a bare
 * integer literal adapts to any numeric target; a float/double literal to a
 * float target. (Type-C literals are polymorphic; `42` fits `uint`, not `42.5`.) */
/* Bounds prove value fits, never storage identity: T[] stays invariant even when T has a bound.
 * Recovery and fresh construction remain separate from strict callable contract proofs. */
enum { NAMED_ORDINARY, NAMED_VALUE, NAMED_INVARIANT };

typedef struct {
    tc_sem *from, *to;
    unsigned char state, mode;
} named_proof_pair;

typedef struct {
    named_proof_pair *slots, local_slots[32];
    named_proof_pair *tasks, local_tasks[32];
    size_t capacity, count, task_capacity, ntasks;
} named_proof;

static size_t named_proof_hash(tc_sem *from, tc_sem *to, unsigned char mode) {
    uintptr_t a = (uintptr_t)from >> 3, b = (uintptr_t)to >> 3;
    return (size_t)((a ^ (a >> 17)) * (uintptr_t)0x9e3779b1u ^ (b ^ (b >> 11)) ^ mode);
}

static named_proof_pair *named_proof_slot(named_proof *p, tc_sem *from, tc_sem *to, unsigned char mode) {
    size_t i = named_proof_hash(from, to, mode) & (p->capacity - 1);
    while (p->slots[i].from && (p->slots[i].from != from || p->slots[i].to != to || p->slots[i].mode != mode))
        i = (i + 1) & (p->capacity - 1);
    return &p->slots[i];
}

static int named_proof_grow(named_proof *p) {
    if (p->capacity > SIZE_MAX / 2 / sizeof(*p->slots)) return 0;
    size_t old_capacity = p->capacity;
    named_proof_pair *old = p->slots;
    named_proof_pair *slots = calloc(old_capacity * 2, sizeof(*slots));
    if (!slots) return 0;
    p->slots = slots;
    p->capacity *= 2;
    for (size_t i = 0; i < old_capacity; i++)
        if (old[i].from) *named_proof_slot(p, old[i].from, old[i].to, old[i].mode) = old[i];
    if (old != p->local_slots) free(old);
    return 1;
}

static int named_proof_push(named_proof *p, tc_sem *from, tc_sem *to, unsigned char finish, unsigned char mode) {
    if (!from || !to || from == to) return 1;
    if (p->ntasks == p->task_capacity) {
        if (p->task_capacity > SIZE_MAX / 2 / sizeof(*p->tasks)) return 0;
        size_t capacity = p->task_capacity * 2;
        named_proof_pair *tasks = malloc(capacity * sizeof(*tasks));
        if (!tasks) return 0;
        memcpy(tasks, p->tasks, p->ntasks * sizeof(*tasks));
        if (p->tasks != p->local_tasks) free(p->tasks);
        p->tasks = tasks;
        p->task_capacity = capacity;
    }
    p->tasks[p->ntasks++] = (named_proof_pair){from, to, finish, mode};
    return 1;
}

static int variant_unused_never(tc_check *cc, tc_sem *from, int index) {
    scoped_proof context = {.cc = cc, .caller = cc->scope,
        .global = cc->global_scope ? cc->global_scope : cc->scope, .source = tc_scope_cur_src()};
    int result = from->members[index]->kind == TCS_NEVER && scoped_variant_unused(&context, from, index) > 0;
    if (context.arena_ready) tc_arena_destroy(&context.temporary);
    return result > 0;
}

/* Bounds reveal callable obligations, but never establish identity between generic parameters. */
static int cast_callable_presence(tc_check *cc, tc_sem *from, tc_sem *to, int checked, int *generic) {
    int found = from->contains_function || to->contains_function;
    if (found && !checked) return 1;
    tc_scope *caller = cc->scope;
    named_scan scan = {0};
    scan.seen = scan.local_seen; scan.stack = scan.local_stack;
    scan.capacity = scan.stack_capacity = 32;
    named_scan_push(&scan, from); named_scan_push(&scan, to);
    while (scan.nstack) {
        tc_sem *type = scan.stack[--scan.nstack];
        if (named_scan_seen(&scan, type)) continue;
        found |= type->contains_function;
        if (type->kind == TCS_NAMED) {
            tc_sym *symbol = semantic_generic_symbol(caller, type);
            if (symbol && symbol->kind == TC_SYM_GENERIC) {
                *generic = 1;
                named_scan_push(&scan, symbol->decl_type);
                if (symbol->type != symbol->decl_type) named_scan_push(&scan, symbol->type);
            }
        }
        if (found && (!checked || *generic)) break;
        named_scan_push(&scan, type->elem);
        named_scan_push(&scan, tc_sem_guard_type(type));
        for (int i = 0; i < type->nmembers; i++) named_scan_push(&scan, type->members[i]);
    }
    if (scan.seen != scan.local_seen) free(scan.seen);
    if (scan.stack != scan.local_stack) free(scan.stack);
    return found;
}

/* -1 leaves unrelated casts to their existing rules; 0 rejects, 1 validates or defers an instance. */
int callable_cast_fit(tc_check *cc, tc_expr *cast, tc_sem *from, tc_sem *to) {
    if (!cast || !from || !to || from->kind == TCS_ERROR || to->kind == TCS_ERROR ||
        from->kind == TCS_ANY || to->kind == TCS_ANY) return -1;
    int checked = cast->cast_op != TC_CAST_AS;
    if (from->kind == TCS_NULL || (checked && to->kind == TCS_NULL)) return -1;
    tc_sem *source = from->kind == TCS_NULLABLE ? from->elem : from;
    tc_sem *target = to->kind == TCS_NULLABLE ? to->elem : to;
    int variants = scoped_variant_decl(source) && scoped_variant_decl(target);
    int shape = variants || source->kind == TCS_FUNCTION || target->kind == TCS_FUNCTION ||
        source->kind == TCS_NAMED || target->kind == TCS_NAMED ||
        (source->kind == target->kind &&
         (source->kind == TCS_ARRAY || source->kind == TCS_STRUCT || source->kind == TCS_TUPLE ||
          (source->kind == TCS_NOMINAL && source->decl == target->decl)));
    if (!shape) return -1;
    if (from == to || (checked && source == target)) return 1;
    int generic = 0;
    int callable = cast_callable_presence(cc, from, to, checked, &generic);
    if (!variants && !callable) return -1;
    if (checked && generic) return 1;
    if (variants) {
        if (!checked && from->kind == TCS_NULLABLE && to->kind != TCS_NULLABLE) return 0;
        tc_sem *required = target;
        if (checked && source->decl == target->decl && target->ctor) {
            required = tc_sem_nominal_g(cc->sem, target->decl, target->name, target->namelen,
                                        target->members, target->nmembers);
            if (tc_sem_is_const(target)) required = tc_sem_const(cc->sem, required);
        }
        scoped_proof context = {.cc = cc, .caller = cc->scope,
            .global = cc->global_scope ? cc->global_scope : cc->scope, .source = tc_scope_cur_src()};
        int considered = 0;
        int matched = scoped_variant_matches(&context, source, required, NULL, &considered);
        if (context.arena_ready) tc_arena_destroy(&context.temporary);
        return matched >= 0 && (checked ? matched > 0 : matched == considered);
    }
    if (!checked && cast->a && (cast->a->kind == TC_E_ARRAY || cast->a->kind == TC_E_STRUCT ||
                                cast->a->kind == TC_E_TUPLE))
        return assignable_ctx(cc, cast->a, from, to);
    return prove_type_ctx(cc, checked ? source : from, checked ? target : to, TC_REL_CONVERSION_FREE);
}

/* Each pair is proved once; an active bound obligation cannot prove itself. */
static int unproven_named(tc_check *cc, tc_sem *from, tc_sem *to) {
    if (!from || !to || from == to) return 0;
    named_proof proof = {0};
    proof.slots = proof.local_slots;
    proof.tasks = proof.local_tasks;
    proof.capacity = proof.task_capacity = 32;
    int unproven = 1;
#define PROOF_PUSH(f, t, done, mode) do { if (!named_proof_push(&proof, (f), (t), (done), (mode))) goto finish; } while (0)
    PROOF_PUSH(from, to, 0, NAMED_ORDINARY);
    while (proof.ntasks) {
        named_proof_pair task = proof.tasks[--proof.ntasks];
        from = task.from;
        to = task.to;
        unsigned char mode = task.mode;
        named_proof_pair *slot = named_proof_slot(&proof, from, to, mode);
        if (task.state) { slot->state = 2; continue; }
        if (slot->state == 2) continue;
        if (slot->state == 1) goto finish;
        if (proof.count >= proof.capacity / 2) {
            if (!named_proof_grow(&proof)) goto finish;
            slot = named_proof_slot(&proof, from, to, mode);
        }
        *slot = (named_proof_pair){from, to, 1, mode};
        proof.count++;
        PROOF_PUSH(from, to, 1, mode);
        if (from->kind == TCS_ERROR || to->kind == TCS_ERROR ||
            from->kind == TCS_ANY || to->kind == TCS_ANY) continue;
        if (mode == NAMED_INVARIANT) {
            if (((sem_is_value_struct(from) && sem_is_value_struct(to)) ||
                 (scoped_variant_decl(from) && scoped_variant_decl(to)) ||
                 (is_enum_sem(from) && is_enum_sem(to)) ||
                 (sem_decl_is(from, TC_T_STRENUM) && sem_decl_is(to, TC_T_STRENUM)) ||
                 ((sem_decl_is(from, TC_T_INTERFACE) || from->kind == TCS_JOIN) &&
                  (sem_decl_is(to, TC_T_INTERFACE) || to->kind == TCS_JOIN))) &&
                tc_sem_prove(cc->sem, from, to, TC_REL_IDENTITY, NULL)) continue;
            if (from->kind != to->kind || from->qualifiers != to->qualifiers ||
                from->kind == TCS_NAMED) goto finish;
            if (from->kind == TCS_NOMINAL && from->decl != to->decl) goto finish;
            if (from->kind == TCS_FUNCTION) {
                if (from->nmembers != to->nmembers || from->flag != to->flag ||
                    tc_sem_returns_new(from) != tc_sem_returns_new(to) ||
                    tc_sem_guard_param(from) != tc_sem_guard_param(to)) goto finish;
                for (int i = 0; i < from->nmembers; i++)
                    if (tc_sem_permissions(from, i) != tc_sem_permissions(to, i)) goto finish;
            }
        } else if (from->kind == TCS_NEVER) continue;
        if (mode != NAMED_INVARIANT && tc_sem_is_const(to)) {
            from = tc_sem_unqual(cc->sem, tc_sem_const(cc->sem, from));
            to = tc_sem_unqual(cc->sem, to);
            if (from == to) continue;
        }
        if (mode != NAMED_INVARIANT && to->kind == TCS_NULLABLE && from->kind != TCS_NULLABLE) {
            if (from->kind != TCS_NULL) PROOF_PUSH(from, to->elem, 0, mode);
            continue;
        }
        if (from->kind == TCS_NAMED) {
            tc_sym *fy = cc->scope ? tc_scope_lookup(cc->scope, from->name, from->namelen) : NULL;
            if (!fy || fy->kind != TC_SYM_GENERIC) continue;
            if (to->kind == TCS_NAMED) {
                tc_sym *ty = cc->scope ? tc_scope_lookup(cc->scope, to->name, to->namelen) : NULL;
                if (!ty || ty->kind != TC_SYM_GENERIC) continue;
            }
            if (mode == NAMED_INVARIANT) goto finish;
            tc_sem *bound = generic_constraint(cc, from);
            if (!bound || bound == from) goto finish;
            if (tc_sem_assignable(cc->sem, bound, to)) PROOF_PUSH(bound, to, 0, mode);
            else if (!assignable_ctx(cc, NULL, bound, to)) goto finish;
            continue;
        }
        if (to->kind == TCS_NAMED) {
            tc_sym *ty = cc->scope ? tc_scope_lookup(cc->scope, to->name, to->namelen) : NULL;
            if (ty && ty->kind == TC_SYM_GENERIC) goto finish;
            continue;
        }
        if (sem_is_value_struct(from) && sem_is_value_struct(to) && from->decl != to->decl &&
            (from->kind == TCS_NOMINAL || to->kind == TCS_NOMINAL)) {
            if (tc_sem_prove(cc->sem, from, to, TC_REL_CONVERSION_FREE, NULL)) continue;
            goto finish;
        }
        if (from->kind != to->kind) continue;
        switch (from->kind) {
            case TCS_ARRAY:
                PROOF_PUSH(from->elem, to->elem, 0, NAMED_INVARIANT);
                break;
            case TCS_NULLABLE:
                PROOF_PUSH(from->elem, to->elem, 0, mode);
                break;
            case TCS_STRUCT: case TCS_TUPLE: case TCS_NOMINAL: case TCS_FUNCTION: {
                if (from->kind == TCS_NOMINAL && from->decl != to->decl) break;
                unsigned char child_mode = mode;
                if (from->kind == TCS_FUNCTION) {
                    child_mode = mode == NAMED_INVARIANT ? mode : NAMED_VALUE;
                    PROOF_PUSH(tc_sem_guard_type(from), tc_sem_guard_type(to), 0, child_mode);
                    PROOF_PUSH(from->elem, to->elem, 0, child_mode);
                } else if (from->kind != TCS_TUPLE) {
                    child_mode = NAMED_INVARIANT;
                }
                int n = from->nmembers < to->nmembers ? from->nmembers : to->nmembers;
                for (int i = n; i-- > 0;) {
                    if (from->kind == TCS_NOMINAL && variant_unused_never(cc, from, i)) continue;
                    if (from->kind == TCS_FUNCTION && mode != NAMED_INVARIANT)
                        PROOF_PUSH(to->members[i], from->members[i], 0, child_mode);
                    else PROOF_PUSH(from->members[i], to->members[i], 0, child_mode);
                }
                break;
            }
            default: break;
        }
    }
    unproven = 0;
finish:
#undef PROOF_PUSH
    if (proof.slots != proof.local_slots) free(proof.slots);
    if (proof.tasks != proof.local_tasks) free(proof.tasks);
    return unproven;
}

int assignable_ctx(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *to) {
    tc_sem *tt = (to->kind == TCS_NULLABLE) ? to->elem : to;
    tc_sem *ff = (from->kind == TCS_NULLABLE) ? from->elem : from;
    if (e && is_int(tt->kind) && int_literal_fits(e, tt->kind)) check_literal_range(cc, e, tt->kind);
    if (e && e->kind == TC_E_DO && e->block && stmt_has_return(e->block))   /* a do-expr's returns adapt to the target */
        return from == to || do_returns_adapt(cc, e->block, to);
    if (e && e->kind == TC_E_IF && e->b && e->c)        /* an if-expr's branches adapt to the target */
        return from == to || (assignable_ctx(cc, e->b, type_of(cc, e->b), to) && assignable_ctx(cc, e->c, type_of(cc, e->c), to));
    if (e && (e->kind == TC_E_MATCH || e->kind == TC_E_SELECT) && e->ncases > 0) {   /* the arms adapt to the target too */
        if (from == to) return 1;
        for (int i = 0; i < e->ncases; i++)
            if (e->cases[i].body && !assignable_ctx(cc, e->cases[i].body, type_of(cc, e->cases[i].body), to)) return 0;
        return 1;
    }
    if (e && e->kind == TC_E_LETIN && e->a)             /* a `let … in body` adapts its body to the target */
        return assignable_ctx(cc, e->a, type_of(cc, e->a), to);
    if (e && e->kind == TC_E_LAMBDA && tt->kind == TCS_FUNCTION && e->nparams != tt->nmembers) {   /* spec 2.9.25: a lambda declares the
                                                                                                  * function type's parameter count */
        diag(cc, e, TC_RULE_TYPE_MISMATCH, "the lambda declares %d parameter(s), the function type takes %d", e->nparams, tt->nmembers);
        return 0;
    }
    if (literal_goes_beyond(cc, e, to)) return 0;
    /* a string-enum target accepts only a string *literal* naming one of its cases —
     * an invalid literal or a runtime string can't be verified (checked before the
     * assignable short-circuit, which would let any string through) */
    if (tt->kind == TCS_NOMINAL && e) {
        tc_decl *td = (tc_decl *)tt->decl;
        if (td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_STRENUM) {
            tc_type *se = td->aliased;
            if (e->kind == TC_E_STR) {
                for (int i = 0; i < se->nsenum; i++)
                    if (se->senumlens[i] == (int)e->tok.len && memcmp(se->senum[i], e->tok.start, e->tok.len) == 0) return 1;
                diag(cc, e, TC_RULE_TYPE_MISMATCH, "string literal is not a value of the string-enum");
                return 0;
            }
            if (((from->kind == TCS_NULLABLE) ? from->elem : from)->kind == TCS_STRING) {
                diag(cc, e, TC_RULE_TYPE_MISMATCH, "a runtime string cannot satisfy a string-enum type");
                return 0;
            }
        }
    }
    if (scoped_variant_decl(ff) && ff->decl == tt->decl && scoped_variant_decl(tt)) {
        if (prove_type_ctx(cc, from, to, TC_REL_CONVERSION_FREE)) return 1;
        if ((from->kind == TCS_NULLABLE && to->kind != TCS_NULLABLE) ||
            (tc_sem_is_const(ff) && !tc_sem_is_const(tt))) return 0;
        return e && variant_constructor_contextual(cc, e, ff, tt)
            ? assignable_by_shape(cc, e, from, ff, tt) : 0;
    }
    if (ff->kind == TCS_FUNCTION && tt->kind == TCS_FUNCTION) {
        if (prove_type_ctx(cc, from, to, TC_REL_CONVERSION_FREE)) return 1;
        return e && e->kind == TC_E_LAMBDA ? assignable_by_shape(cc, e, from, ff, tt) : 0;
    }
    if (ff->kind == TCS_NAMED && is_iface_nominal(tt))
        return prove_type_ctx(cc, from, to, TC_REL_CONVERSION_FREE);
    if (tc_sem_assignable(cc->sem, from, to)) {
        if (!unproven_named(cc, from, to)) return 1;
        if (e && (e->kind == TC_E_ARRAY || e->kind == TC_E_STRUCT || e->kind == TC_E_TUPLE))
            return assignable_by_shape(cc, e, from, ff, tt);
        return 0;
    }
    if (tc_sem_is_const(ff) && !tc_sem_is_const(tt)) return 0;
    if (tt->kind == TCS_JOIN && tt->nmembers > 0) {              /* `A & B` target: the value must satisfy EVERY member —
                                                                  * recurse so a class reaches the nominal-implements /
                                                                  * structural-satisfaction legs below per interface */
        int all = 1;
        for (int i = 0; i < tt->nmembers && all; i++) {
            tc_sem *member = tc_sem_is_const(tt) ? tc_sem_const(cc->sem, tt->members[i]) : tt->members[i];
            if (!assignable_ctx(cc, e, from, member)) all = 0;
        }
        if (all) return 1;
    }
    { int a = assignable_to_nominal(cc, e, ff, tt); if (a != ACTX_FALLTHROUGH) return a; }
    if (tt->kind == TCS_STRING && ff->kind == TCS_NOMINAL &&              /* string-enum → string */
        tc_is_strenum_decl((tc_decl *)ff->decl)) return 1;
    return assignable_by_shape(cc, e, from, ff, tt);
}

/* does a type mention a bare generic parameter anywhere? */
/* Does `t` mention the generic parameter `name` anywhere INSIDE a structure (array element, nullable
 * payload, struct field, function param/return …) — i.e. as something other than the bare `T`?
 * A structural mention PINS the parameter at a call site: `xs: T[]` fixes T to the element type
 * exactly (mutable positions are invariant), so bare `T` arguments must then fit THAT T rather
 * than widening it. Used by the generic call-site re-check. */
int sem_mentions_named_structurally(tc_sem *t, const char *name, int len, int depth) {
    return find_component(NULL, t, FIND_PARAM, name, len, depth == 0, NULL) != NULL;
}

/* Does `t` mention the generic parameter `name` at all, including guard claims? */
int sem_mentions_named(tc_sem *t, const char *name, int len, int depth) {
    (void)depth;
    return find_component(NULL, t, FIND_PARAM, name, len, 0, NULL) != NULL;
}

int sem_has_named(tc_sem *t, int depth) {
    (void)depth;
    return find_component(NULL, t, FIND_PARAM, NULL, 0, 0, NULL) != NULL;
}

/* An integer-backed enum — the nominal member of the BNT family below. A STRING enum is not one:
 * it lowers to a string POINTER, so `Tag?` is an ordinary reference nullable. */
int sem_is_int_enum(tc_sem *s) {
    if (!s || s->kind != TCS_NOMINAL) return 0;
    const tc_decl *d = (const tc_decl *)s->decl;
    if (d == &tc_b_chanstatus || d == &tc_b_procstatus) return 1;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_ENUM;
}

/* A "basic nullable type" (BNT): a nullable of a basic *value* type — int/uint/byte/f32/f64/bool
 * AND integer-backed enums. These need boxing and are disallowed in channels/FFI/globals/un-narrowed
 * operators. string?, class? etc. are reference nullables and are fine.
 *
 * Enums belong here because they encode to a plain u64 (tc_codegen.c: "enums encode to integers"),
 * so a nullable enum is a nullable SCALAR and needs a null bit exactly like `uint?`. Omitting them
 * made `Color?` a nullable POINTER instead: no bit was allocated, null became the all-zero value —
 * which is precisely the encoding of the FIRST enum case — and `let c: Color? = Color.Red` read
 * back as null while every later case was fine. The reference classifies them the same way
 * (verbatim: "Channel element type cannot be a nullable basic type 'Color?'"), and its
 * visitInstanceCheckExpression notes nullable basics "since 2026-07-22 include ENUMS". Keep this
 * in step with sem_scalar_nullable (tc_cg_ctx.c), which is
 * the codegen half of the same question. */
int is_bnt(tc_sem *t) {
    if (!t || t->kind != TCS_NULLABLE) return 0;
    tc_sem_kind k = t->elem->kind;
    if (k == TCS_NOMINAL) return sem_is_int_enum(t->elem) || sem_opaque_kind(t->elem) == 1;
    return k == TCS_INT || k == TCS_UINT || k == TCS_BYTE || k == TCS_F32 || k == TCS_F64 || k == TCS_BOOL;
}

/* A condition — and the operands of `!`, `&&`, `||` — may not be a nullable BASIC.
 *
 * For a nullable basic, falsy means "null OR zero/false", so `if x` cannot be read as a presence
 * test: an absent value and a present 0 take the same branch. Nullable OBJECTS stay legal, because
 * only null is falsy for them and the question is unambiguous. It lands where Kotlin and Swift
 * already are.
 *
 * A nullable whose base is a type PARAMETER is rejected too. `U?` is a basic or an object
 * depending on the instantiation, so one source line would mean two different things — and the
 * checker runs before monomorphization, so it cannot tell which. Undecidable is not a licence to
 * accept.
 *
 * Returns 1 when the operand is usable, 0 when it has diagnosed. */
int cond_operand_ok(tc_check *cc, tc_expr *e, tc_sem *t, const char *pos, tc_rule code) {
    if (e && e->kind == TC_E_ASSIGN && e->op == TC_TOK_ASSIGN && e->b &&   /* spec 2.9.24: a condition that assigns a constant is decided in advance */
        (is_int_literal(e->b) || is_float_literal(e->b) || e->b->kind == TC_E_BOOL || e->b->kind == TC_E_STR || e->b->kind == TC_E_NULL ||
         (e->b->kind == TC_E_IDENT && cc->scope && tc_scope_lookup(cc->scope, e->b->name, e->b->namelen) &&
          tc_scope_lookup(cc->scope, e->b->name, e->b->namelen)->fixed)))
        diag(cc, e, TC_RULE_EXPR_ASSIGNMENT_CONDITION, "%s assigns a constant: its outcome is decided in advance", pos);
    if (!t) return 1;
    if (t->kind == TCS_BOOL) return 1;                     /* the ordinary case */
    if (t->kind == TCS_ERROR || t->kind == TCS_ANY) return 1;   /* already broken — do not pile on */
    if (t->kind == TCS_VOID) {                             /* spec 2.9.8: a void expression is no condition */
        diag(cc, e, TC_RULE_EXPR_VOID_VALUE, "'void' has no value - it cannot be %s", pos);
        return 0;
    }

    if (t->kind == TCS_NULLABLE) {
        if (!t->elem || sem_never_falsy(t->elem)) return 1; /* a nullable OBJECT: an honest presence test */

        /* The question is "is the payload provably content-blind?", NOT "is it provably a basic?".
         * Asked the other way round it fails OPEN: a type parameter is not provably a basic, so
         * `U?` would slip through and mean different things per instantiation. That exact inversion
         * was the bug in the first version of the 2026-08-17 falsy-edge fix. */
        if (t->elem->kind == TCS_NAMED)
            diag(cc, e, code,
                 "a nullable type parameter cannot be used as %s - whether null reads as false depends "
                 "on how the parameter is instantiated; write 'x != null'", pos);
        else
            diag(cc, e, code,
                 "a nullable basic cannot be used as %s - null and a present zero would take the same "
                 "branch; say which you mean: 'x != null' to test presence, 'x!' to assert it, "
                 "or 'x ?? <default>'", pos);
        return 0;
    }

    if (sem_never_falsy(t)) return 1;                      /* a plain object: only null is falsy */

    /* A BARE type parameter defers to the operator-constraint system: `fn f<T || !T -> bool>(x: T)`
     * declares that T supports `!`, and a caller that violates it is TCE06004 at the CALL SITE. That
     * is a real check, not a shrug, so this is deferral rather than a silent yes. (A NULLABLE type
     * parameter is different and stays rejected above: no constraint can express "and null does not
     * collide with zero at this instantiation".) */
    if (t->kind == TCS_NAMED) {                            /* spec 2.9.8: a bare type parameter may be a number */
        diag(cc, e, TC_RULE_EXPR_NUMBER_CONDITION, "a type parameter cannot be used as %s - '%.*s' may be a number; compare it explicitly", pos, t->namelen, t->name);
        return 0;
    }

    /* Everything left is a VALUE — a number, an enum's backing integer, or a bare type parameter.
     * Kotlin and Swift both refuse these outright, and so do we: a condition
     * asks "is this present or true", and a number answers neither. Objects are the exception,
     * strings included — `if ""` is TRUE, because only null is falsy for them. */
    {
        char tn[128];
        tc_sem_to_string(t, tn, sizeof tn);
        diag(cc, e, TC_RULE_EXPR_NUMBER_CONDITION, "%s must be a bool or an object - '%s' is a value; compare it "
             "explicitly, e.g. 'x != 0'", pos, tn);
    }
    return 0;
}


typedef struct ffi_visit { tc_sem *t; struct ffi_visit *up; } ffi_visit;

static int ffi_value_fault(tc_check *cc, tc_sem *t, const ffi_visit *up);

static int ffi_struct_fault(tc_check *cc, tc_sem *t, const ffi_visit *up) {
    for (const ffi_visit *v = up; v; v = v->up) if (v->t == t) return FFI_OK;
    ffi_visit here = { t, (ffi_visit *)up };
    if (t->kind == TCS_STRUCT) {
        for (int i = 0; i < t->nmembers; i++) {
            int fault = ffi_value_fault(cc, t->members[i], &here);
            if (fault) return fault;
        }
        return FFI_OK;
    }
    tc_type *b = ((tc_decl *)t->decl)->aliased;
    for (int i = 0; i < b->nfields; i++) {
        tc_sem *field = member_type(cc, NULL, t, b->fields[i].name, b->fields[i].namelen);
        int fault = ffi_value_fault(cc, field, &here);
        if (fault) return fault;
    }
    return FFI_OK;
}

static int ffi_value_fault(tc_check *cc, tc_sem *t, const ffi_visit *up) {
    if (!t) return FFI_OK;
    switch (t->kind) {
        case TCS_ERROR: case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_F32: case TCS_F64: case TCS_BOOL: case TCS_STRING:
            return FFI_OK;
        case TCS_NULLABLE: {
            if (is_bnt(t)) return FFI_NULLABLE_BASIC;
            return ffi_value_fault(cc, t->elem, up);
        }
        case TCS_ARRAY: return ffi_value_fault(cc, t->elem, up);
        case TCS_STRUCT: return ffi_struct_fault(cc, t, up);
        case TCS_NOMINAL: {
            const tc_decl *d = (const tc_decl *)t->decl;
            if (!d || !d->aliased || sem_is_builtin_decl(t->decl)) return FFI_NO_REPRESENTATION;
            if (d->aliased->kind == TC_T_STRUCT) return ffi_struct_fault(cc, t, up);
            return d->aliased->kind == TC_T_ENUM || d->aliased->kind == TC_T_STRENUM || d->aliased->kind == TC_T_OPAQUE
                ? FFI_OK : FFI_NO_REPRESENTATION;
        }
        default: return FFI_NO_REPRESENTATION;
    }
}

int ffi_param_fault(tc_check *cc, tc_sem *t) {
    return ffi_value_fault(cc, t, NULL);
}

int ffi_result_fault(tc_check *cc, tc_sem *t) {
    if (!t || t->kind == TCS_VOID) return FFI_OK;
    if (t->kind != TCS_TUPLE) return ffi_value_fault(cc, t, NULL);
    for (int i = 0; i < t->nmembers; i++) {
        int fault = ffi_value_fault(cc, t->members[i], NULL);
        if (fault) return fault;
    }
    return FFI_OK;
}
