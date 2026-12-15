/**
 * tc_chk_expr.c - The demand-driven expression query itself — `type_of`, lazy, memoized and cycle-detecting — plus one
 * `type_of_<kind>` per expression form. Calls, member accesses and match/select live in their own
 * modules; everything else that has a type is typed here.
 */
#include "tc_chk.h"

/* Look up a name, reporting whether it's a *capture* — found in an enclosing
 * function's scope (a non-module scope reached after crossing a fn boundary). */
static tc_sym *lookup_capture(tc_scope *sc, const char *name, int len, int *captured) {
    *captured = 0;
    int crossed = 0;
    for (; sc; sc = sc->parent) {
        tc_sym *s = tc_scope_lookup_local(sc, name, len);
        if (s) { *captured = crossed && sc->parent != NULL; return s; }   /* parent!=NULL ⇒ not the module */
        if (sc->fn_boundary) crossed = 1;
    }
    return NULL;
}

/* Can a value of this type cross into an owner process (a `when` body's capture or result)?
 * Numbers, strings, the status enums, handles to processes, channels and shared structures,
 * and enums: things with no mutable heap behind them, or a VM-side handle. */
int sem_sendable(tc_sem *t) {
    if (!t) return 0;
    switch (t->kind) {
        case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_F32: case TCS_F64: case TCS_BOOL:
        case TCS_STRING: case TCS_NULL: case TCS_VOID: case TCS_NEVER: return 1;
        case TCS_NULLABLE: return sem_sendable(t->elem);
        case TCS_NOMINAL: {
            const void *d = t->decl;
            if (d == (const void *)&tc_b_process || d == (const void *)&tc_b_channel || d == (const void *)&tc_b_sender ||
                d == (const void *)&tc_b_receiver || d == (const void *)&tc_b_chanstatus || d == (const void *)&tc_b_procstatus) return 1;
            const tc_decl *td = (const tc_decl *)d;
            if (td && td->kind == TC_D_TYPE && td->aliased &&
                (td->aliased->kind == TC_T_ENUM || td->aliased->kind == TC_T_STRENUM)) return 1;
            return sem_std_shared(t);
        }
        default: return 0;
    }
}

/* Is `e` part of an optional chain (a `?.` appears upstream in its access chain)?
 * Then a plain `.` downstream is implicitly optional and needs no TCE070. */
int in_optional_chain(tc_expr *e) {
    while (e) {
        if (e->paren) break;
        if (e->kind == TC_E_MEMBER) { if (e->op == TC_TOK_QDOT) return 1; e = e->a; }
        else if (e->kind == TC_E_CALL) { if (e->op == TC_TOK_QUESTION) return 1; e = e->a; }
        else if (e->kind == TC_E_INDEX || e->kind == TC_E_DENULL) e = e->a;
        else break;
    }
    return 0;
}

/* `throw e` is NEVER, but its operand still has to be TYPED — codegen reads each
 * sub-expression's sem to pick the STR_CAT variant, and an unvisited node has none,
 * so `throw "w " + id` concatenated `id` as a raw POINTER (printed as hex) instead
 * of as an unsigned. This hid for as long as the operand was a bare literal and the rest of
 * the concat sat OUTSIDE the throw, where it got typed on the way past. */
static tc_sem *type_of_throw(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    if (e->a) {
        tc_sem *ms = tc_type_of(cc, e->a);
        if (ms && ms->kind != TCS_STRING && ms->kind != TCS_ERROR && ms->kind != TCS_NEVER)
            diag(cc, e, TC_RULE_EXPR_THROW_NOT_STRING, "'throw' requires a string message");
    }
    r = P(cc, TCS_NEVER); return r;
    return r;
}

/* Which `let` being initialized declares `name` (innermost first), or -1. A plain `let` names one
 * binding; a destructuring `let` names each of its elements. */
static int initializing_index(tc_check *cc, const char *name, int len) {
    for (int i = cc->ninitializing - 1; i >= 0; i--) {
        const tc_vardecl *v = (const tc_vardecl *)cc->initializing[i];
        if (!v->dkind) { if (v->name && name_eq(v->name, v->namelen, name, len)) return i; continue; }
        for (int k = 0; k < v->ndelems; k++)
            if (v->delems[k] && name_eq(v->delems[k], v->delemlens[k], name, len)) return i;
    }
    return -1;
}

/* Receiver captures cross the same transport boundaries as explicit local captures. */
static void check_receiver_capture(tc_check *cc, tc_expr *e) {
    tc_sem *receiver = (tc_sem *)cc->this_type;
    if (!receiver || !cc->lambda_depth) return;
    int owner = 0, arena = 0;
    for (tc_scope *q = cc->scope; q; q = q->parent) {
        tc_sym *self = tc_scope_lookup_local(q, "Self", 4);
        if (q->fn_boundary && self && self->kind == TC_SYM_TYPE && self->decl == receiver->decl) break;
        owner |= q->when_body != 0;
        arena |= q->arena_body != 0;
    }
    if (owner && !sem_sendable(receiver))
        diag(cc, e, TC_RULE_SHARED_INVALID_CAPTURE, "'this' cannot be captured by an owner body");
    if (arena && !tc_arena_scalar(receiver))
        diag(cc, e, TC_RULE_BUILDER_INELIGIBLE_CAPTURE, "'this' is not an eligible message builder capture");
}

static int attr_of_field_init(tc_check *cc, const tc_expr *e) {
    const tc_type *t = cc->field_init_of;
    for (int i = 0; t && i < t->nattrs; i++)
        if (!t->attrs[i].is_static && name_eq(t->attrs[i].name, t->attrs[i].namelen, e->name, e->namelen)) return 1;
    return 0;
}

/* `TC_E_THIS` */
static tc_sem *type_of_this(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    if (cc->in_static) diag(cc, e, TC_RULE_CLASS_STATIC_INSTANCE_ACCESS, "cannot use 'this' in a static method");
    else if (cc->field_init_of) diag(cc, e, TC_RULE_CLASS_THIS_IN_INITIALIZER, "an attribute initializer cannot use 'this'");
    else if (!cc->this_type) diag(cc, e, TC_RULE_EXPR_THIS_OUTSIDE, "'this' exists only in a method of a class, an implementation or a prototype");
    else check_receiver_capture(cc, e);
    r = cc->this_type ? (tc_sem *)cc->this_type : P(cc, TCS_ANY); return r;
    return r;
}

/* The parent of a name says how it uses it, before the name is typed: 1 as a method's receiver
 * or a select arm's channel, 2 passed on. Only an inbox's receive end reads it (check_inbox_use);
 * a name's `mode` has no other use. */
void tc_mark_inbox_use(tc_expr *e, int kind) {
    if (e && e->kind == TC_E_IDENT && !e->mode) e->mode = kind;
}

/* An inbox's receive end lives in one place (TCE34016): it is never captured, and it is used only
 * as a method's receiver or a select arm's channel, or passed on (an argument, a return value, a
 * `let` initializer), which transfers it: a use on any path after a pass is an error, a loop's
 * back edge included. */
static void check_inbox_use(tc_check *cc, tc_expr *e, tc_sym *s) {
    int kind = e->mode;                                    /* set by the parent: tc_mark_inbox_use */
    int crossed = 0;
    for (tc_scope *q = cc->scope; q; q = q->parent) {
        if (tc_scope_lookup_local(q, e->name, e->namelen) == s) {
            if (crossed && q->parent)
                diag(cc, e, TC_RULE_INBOX_INVALID_USE, "an inbox's receive end cannot be captured by a lambda - pass it as an argument");
            break;
        }
        if (q->fn_boundary) crossed = 1;
    }
    if (!kind) {
        diag(cc, e, TC_RULE_INBOX_INVALID_USE, "an inbox's receive end is used by calling its methods, in a 'select', or by passing it "
             "on, which transfers it - it cannot be copied, stored or sent");
        return;
    }
    if (flow_inbox_passed(cc, e))
        diag(cc, e, TC_RULE_INBOX_INVALID_USE, "inbox receive end '%.*s' was transferred on a path to this use", e->namelen, e->name);
}

int tc_arena_scalar(tc_sem *t) {
    if (!t) return 0;
    if (t->kind == TCS_NULLABLE) return tc_arena_scalar(t->elem);
    switch (t->kind) {
    case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_BOOL:
    case TCS_F32: case TCS_F64: case TCS_NULL: return 1;
    default: return t->kind == TCS_NOMINAL && t->decl &&
        ((tc_decl*)t->decl)->aliased && ((tc_decl*)t->decl)->aliased->kind == TC_T_ENUM;
    }
}

/* A field of a lightweight struct or variant: a scalar, enum, string or string union, nullable or not (spec 3.10.3).
 * 2 when it is a type parameter, decided after substitution. */
static int lightweight_field(tc_sem *t) {
    if (!t) return 0;
    if (t->kind == TCS_NULLABLE) t = t->elem;
    if (t->kind == TCS_ERROR || tc_arena_scalar(t) || t->kind == TCS_STRING || is_strenum_sem(t)) return 1;
    return t->kind == TCS_NAMED ? 2 : 0;
}

int tc_lightweight(tc_check *cc, tc_sem *t) {
    int r = lightweight_field(t);
    if (r) return r;
    if (t->kind == TCS_NULLABLE) t = t->elem;
    if (t->kind == TCS_STRUCT) {
        r = 1;
        for (int i = 0; i < t->nmembers; i++) {
            int f = lightweight_field(t->members[i]);
            if (!f) return 0;
            if (f == 2) r = 2;
        }
        return r;
    }
    tc_decl *vd = t->kind == TCS_NOMINAL ? (tc_decl *)t->decl : NULL;   /* a variant, or a generic struct instance `Pair<int>` */
    if (!vd || vd->kind != TC_D_TYPE || !vd->aliased) return 0;
    tc_type *vb = vd->aliased;
    if (vb->kind != TC_T_VARIANT && vb->kind != TC_T_STRUCT) return 0;
    tc_binds b; tc_binds_of_v(&b, vd, t);
    r = 1;
    int nc = vb->kind == TC_T_VARIANT ? vb->nctors : 1;
    for (int ci = 0; ci < nc && r; ci++) {
        int np = vb->kind == TC_T_VARIANT ? vb->ctors[ci].nparams : vb->nfields;
        for (int pi = 0; pi < np; pi++) {
            tc_type *pt = vb->kind == TC_T_VARIANT ? vb->ctors[ci].params[pi].type : vb->fields[pi].type;
            tc_sem *ps = pt ? tc_subst(cc->sem, lower_decl_type(cc, vd, pt), b.p, b.n) : NULL;   /* in the declaring module's scope */
            int f = lightweight_field(ps);
            if (!f) { r = 0; break; }
            if (f == 2) r = 2;
        }
    }
    tc_binds_free(&b);
    return r;
}

/* Spec 2.5.5: a generic function used as a value, by its name or a namespace path, is one instance of it:
 * its explicit type arguments, or those the function-typed parameter it is passed to gives. `r` is the
 * function's own type; the instance's type is returned and stamped on `e`, the error type after a report. */
tc_sem *generic_fn_value(tc_check *cc, tc_expr *e, tc_decl *fd, tc_sem *r) {
    tc_sem *want = cc->fnval_node == (const void *)e ? (tc_sem *)cc->fnval_expected : NULL;
    tc_gbind binds[16]; int nb = fd->ngenerics > 16 ? 16 : fd->ngenerics;
    if (e->ntlist == 0 && want) {
        int open = 0;
        for (int g = 0; g < nb; g++) binds[g] = (tc_gbind){fd->generics[g].name, fd->generics[g].namelen, NULL};
        tc_unify(r, want, binds, nb); tc_unify_symbolic(r, want, binds, nb);
        for (int g = 0; g < nb; g++) open |= !binds[g].type;
        if (open) {
            diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer the type arguments of generic function '%.*s' from this parameter - write '%.*s<...>'",
                 e->namelen, e->name, e->namelen, e->name);
            return P(cc, TCS_ERROR);
        }
    } else if (e->ntlist == 0) {
        diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer the type arguments of generic function '%.*s' used as a value - write '%.*s<...>'",
             e->namelen, e->name, e->namelen, e->name);
        return P(cc, TCS_ERROR);
    } else {
        if (e->ntlist != nb) diag(cc, e, TC_RULE_GENERIC_ARGUMENT_COUNT, "an explicit type argument list gives one type per type parameter: expected %d, got %d", nb, e->ntlist);
        for (int g = 0; g < nb; g++) { binds[g].name = fd->generics[g].name; binds[g].len = fd->generics[g].namelen;
                                       binds[g].type = g < e->ntlist ? tc_lower_type_scoped(cc->sem, cc->scope, e->tlist[g]) : NULL; }
    }
    stamp_call_targs(cc, e, binds, nb);
    e->rdecl = fd;
    return tc_subst(cc->sem, r, binds, nb);
}

/* `TC_E_IDENT` */
static tc_sem *type_of_ident(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sym *s = cc->scope ? tc_scope_lookup(cc->scope, e->name, e->namelen) : NULL;
    if (s && s->kind == TC_SYM_VAR) e->rvar = s->var;
    if (s && s->kind == TC_SYM_FN) { e->rfn = s->decl; e->rfns = s->overloads; e->nrfns = s->noverloads; }
    if (s && !s->type) {                              /* a module-level or namespace const read before it was typed */
        tc_vardecl *gv = global_var_of(s);
        tc_scope *home = cc->global_scope;
        if (gv && s->decl && s->decl->parent_ns)      /* a namespace const types in the member scope that holds it */
            for (tc_scope *q = cc->scope; q; q = q->parent)
                if (tc_scope_lookup_local(q, e->name, e->namelen) == s) { home = q; break; }
        if (gv && home) bind_global_var(cc, home, s, gv);
        else if (s->kind == TC_SYM_FN && s->decl && s->decl->parent_ns)
            s->type = fn_sig(cc, s->decl);
    }
    if (s && !name_visible(cc, s))
        diag(cc, e, TC_RULE_TCE001, "'%.*s' is defined in another module and not imported here", e->namelen, e->name);
    if (s && cc->blocks) {                            /* a block reserves its names: an outer binding is not read before the inner declaration */
        int later = declared_later_than(cc, s, e->name, e->namelen);
        if (later == 2) diag(cc, e, TC_RULE_DECL_USED_BEFORE_DECLARATION, "'%.*s' is used in its own initializer", e->namelen, e->name);
        else if (later) diag(cc, e, TC_RULE_DECL_USED_BEFORE_DECLARATION, "'%.*s' is used before its declaration", e->namelen, e->name);
        if (later) return r;
    }
    if (s && (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM) && e->ntlist > 0)
        diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: it takes no type arguments", e->namelen, e->name);
    if (s && s->kind == TC_SYM_FN) {                  /* a nested function as a value: codegen finds its entry by the declaration */
        tc_decl *nd = s->decl ? s->decl : s->noverloads > 0 ? s->overloads[0] : NULL;
        if (nd && nd->kind == TC_D_FN && nd->is_nested) e->rdecl = nd;
    }
    if (s && (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM) && cc->scope) {   /* TCE34012: a `when` body captures a local */
        int crossed_when = 0;
        for (tc_scope *q = cc->scope; q; q = q->parent) {
            if (tc_scope_lookup_local(q, e->name, e->namelen) == s) {
                if (crossed_when && q->parent && !sem_sendable((tc_sem *)s->type))
                    diag(cc, e, TC_RULE_SHARED_INVALID_CAPTURE, "'%.*s' is used inside a 'when' body but its type cannot cross to the owner "
                         "- a body may capture only numbers, strings and handles", e->namelen, e->name);
                break;
            }
            if (q->when_body) crossed_when = 1;
        }
    }
    if (s && s->kind == TC_SYM_PARAM) {                  /* a process spawned in a `when` body names the payload */
        int spawned = 0;
        for (tc_scope *q = cc->scope; q; q = q->parent) {
            if (tc_scope_lookup_local(q, e->name, e->namelen) == s) {
                if (spawned && q->when_body && !sem_sendable((tc_sem *)s->type))
                    diag(cc, e, TC_RULE_SHARED_PAYLOAD_ESCAPE, "the owner's payload '%.*s' cannot reach a spawned process", e->namelen, e->name);
                break;
            }
            if (q->spawn_body) spawned = 1;
        }
    }
    tc_sem *copied = NULL;
    if (s && (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM)) {
        int crossed = 0;
        for (tc_scope *q = cc->scope; q; q = q->parent) {
            if (tc_scope_lookup_local(q, e->name, e->namelen) == s) {
                tc_sem *ct = (tc_sem*)s->type;
                if (crossed && q->parent && !q->namespace_decl && ct && tc_lightweight(cc, ct)) copied = (tc_sem *)s->unbound_type;
                if (crossed && q->parent && !q->namespace_decl && (!ct || !tc_lightweight(cc, ct)))
                    diag(cc, e, TC_RULE_BUILDER_INELIGIBLE_CAPTURE, "a message builder may capture only lightweight values (numbers, strings, flat structs and variants): '%.*s'", e->namelen, e->name);
                break;
            }
            if (q->arena_body) crossed = q->arena_body;
        }
    }
    if (!s && cc->in_static && cc->this_type) {   /* bare instance-attr access in a static method */
        tc_decl *cd = (tc_decl *)((tc_sem *)cc->this_type)->decl;
        if (cd && cd->aliased)
            for (int i = 0; i < cd->aliased->nattrs; i++)
                if (!cd->aliased->attrs[i].is_static &&
                    name_eq(cd->aliased->attrs[i].name, cd->aliased->attrs[i].namelen, e->name, e->namelen)) {
                    diag(cc, e, TC_RULE_CLASS_STATIC_INSTANCE_ACCESS, "cannot access instance attribute '%.*s' in a static method", e->namelen, e->name);
                    break;
                }
    }
    if (s && (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM) && s->type &&
        ((tc_sem *)s->type)->kind == TCS_NOMINAL && ((tc_sem *)s->type)->decl == &tc_b_inbox)
        check_inbox_use(cc, e, s);
    if (s && s->result_op && !flow_result_usable(cc, e, s))
        diag(cc, e, TC_RULE_CONCURRENCY_UNCHECKED_RESULT, "'%.*s' is usable only where its status is proven Ok", e->namelen, e->name);
    if (s && s->await_all) await_all_use(cc, e, s);
    if (s && s->kind == TC_SYM_FN && (void *)e != cc->callee_ident) {   /* a rest declaration is called, never taken as a value */
        tc_decl *rd = s->decl ? s->decl : s->noverloads > 0 ? s->overloads[0] : NULL;
        int rp, rk;
        if (rd && rd->kind == TC_D_FN && rest_group_of(rd->params, rd->nparams, &rp, &rk))
            diag(cc, e, TC_RULE_FUNCTION_REST_CONTEXT, "'%.*s' declares a rest group and is not a function value: call it, or write a wrapper that takes arrays",
                 e->namelen, e->name);
    }
    tc_sem *picked = NULL;                               /* an overloaded name as a value is one overload: the expected type's */
    if (s && s->kind == TC_SYM_FN && s->noverloads > 1 && (void *)e != cc->callee_ident && e->ntlist == 0) {
        tc_sem *want = fn_value_want(cc, e);
        int hits = 0;
        if (want && want->kind == TCS_FUNCTION)
            for (int i = 0; i < s->noverloads; i++) {
                tc_sem *sig = fn_sig(cc, s->overloads[i]);
                if (!sig || sig->kind != TCS_FUNCTION || sig->nmembers != want->nmembers) continue;
                int same = 1;
                for (int k = 0; k < sig->nmembers && same; k++) same = same_type_ctx(cc, sig->members[k], want->members[k]);
                if (same) { picked = sig; e->rfn = s->overloads[i]; hits++; if (e->rfn->is_nested) e->rdecl = e->rfn; }
            }
        if (hits != 1) {
            if (!want || want->kind != TCS_FUNCTION)
                diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "'%.*s' is overloaded: a function value is one overload - write the function type it is used as", e->namelen, e->name);
            else if (hits == 0)
                diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "no '%.*s' overload has the parameter types of the expected function type", e->namelen, e->name);
            else
                diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "more than one '%.*s' overload has the parameter types of the expected function type", e->namelen, e->name);
            return r;
        }
    }
    if (s && s->type) {
        /* The declared type, narrowed by whatever the flow graph proves here. */
        r = (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM)
                ? flow_type_at(cc, e, copied ? copied : (tc_sem *)s->type)
                : picked ? picked : (tc_sem *)s->type;
        if (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM)   /* record the use's (possibly narrowed) type for @Type checks */
            record_use_type(cc, e->name, e->namelen, e->line, r);
        else if (s->kind == TC_SYM_FN && s->decl && r->kind == TCS_FUNCTION) {   /* a fn used by name: record its type with param-name display */
            tc_decl *fd = s->decl;
            if (fd->ngenerics > 0 && (void *)e != cc->callee_ident) r = generic_fn_value(cc, e, fd, r);
            else if (fd->ngenerics == 0 && e->ntlist > 0 && (void *)e != cc->callee_ident)
                diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: it takes no type arguments", e->namelen, e->name);
            tc_typerec *tr = record_use_type(cc, e->name, e->namelen, e->line, r);
            if (tr && !tr->display && r->kind == TCS_FUNCTION) { const char *fd = format_fn_display(cc, (tc_decl *)s->decl, r); if (fd) tr->display = fd; }
        }
    }
    else if (s && s->kind == TC_SYM_TYPE && s->decl)   /* type used as a value (variant/enum ctor namespace) */
        r = tc_sem_nominal(cc->sem, s->decl, e->name, e->namelen);
    else if (s && s->kind == TC_SYM_NAMESPACE && !e->member_base) {
        diag(cc, e, TC_RULE_NAMESPACE_NOT_A_VALUE, "'%.*s' is not a value: a namespace or extern declaration may only appear before a '.'", e->namelen, e->name);
        r = P(cc, TCS_ERROR);
    } else {
        int imported = 0;                               /* names bound by an import resolve at LINK time —
                                                         * the single-file conformance runner can't see them */
        const char *use_src = tc_scope_cur_src();
        if (!s && cc->module) for (int ii = 0; ii < cc->module->ndecls && !imported; ii++) {
            tc_decl *id2 = cc->module->decls[ii];
            if (!id2 || id2->kind != TC_D_IMPORT || (use_src && id2->src_path != use_src)) continue;
            if (id2->import_all && !id2->import_src) imported = 1;
            for (int k2 = 0; k2 < id2->nimports && !imported; k2++) {
                const char *bn = id2->imports[k2].alias ? id2->imports[k2].alias : id2->imports[k2].name;
                int bnl = id2->imports[k2].alias ? id2->imports[k2].aliaslen : id2->imports[k2].namelen;
                if (name_eq(bn, bnl, e->name, e->namelen)) imported = 1;
            }
        }
        /* Spec 3.1.17, 3.8: a bare name never resolves to a member of the enclosing class or impl.
         * One that names only a member is reported with the receiver to write; a typo reaches
         * TCE001 like everywhere else. */
        if (!s && cc->this_type) {
            tc_sem *ts = (tc_sem *)cc->this_type;
            tc_decl *cd = ts->kind == TCS_NOMINAL ? (tc_decl *)ts->decl : NULL;
            int member = 0, is_static = 0;
            if (cd && cd->kind == TC_D_TYPE && cd->aliased) {
                for (int i = 0; i < cd->aliased->nattrs && !member; i++) {
                    tc_attr *at = &cd->aliased->attrs[i];
                    if (at->name && name_eq(at->name, at->namelen, e->name, e->namelen)) { member = 1; is_static = at->is_static; }
                }
                for (int i = 0; i < cd->aliased->nmethods && !member; i++) {
                    tc_method *mm = &cd->aliased->methods[i];
                    if (tc_method_answers_to(mm, e->name, e->namelen)) { member = 1; is_static = mm->is_static; }
                }
            }
            if (member) {
                int bl = 0; const char *bn = tc_decl_basename(cd, &bl);
                if (is_static)
                    diag(cc, e, TC_RULE_CLASS_BARE_MEMBER, "'%.*s' is a static member of '%.*s': write '%.*s.%.*s'",
                         e->namelen, e->name, bl, bn, bl, bn, e->namelen, e->name);
                else if (!cc->in_static)              /* TCE33008 above already reports an instance member in static code */
                    diag(cc, e, TC_RULE_CLASS_BARE_MEMBER, "'%.*s' is a member of '%.*s': write 'this.%.*s'",
                         e->namelen, e->name, bl, bn, e->namelen, e->name);
                return P(cc, TCS_ERROR);
            }
        }
        tc_sem_kind pctor;
        if (!s && cc->scope && !imported &&              /* use-before-decl / typo */
            !(e->namelen == 7 && memcmp(e->name, "process", 7) == 0) &&  /* `process.<intrinsic>` namespace */
            !(prim_ctor_kind(e->name, e->namelen, &pctor) && pctor == TCS_STRING)) {  /* the `string(x)` callee */
            int self = initializing_index(cc, e->name, e->namelen);
            if (self >= 0 && cc->lambda_depth > cc->initializing_lambda[self])
                diag(cc, e, TC_RULE_DECL_USED_BEFORE_DECLARATION, "'%.*s' is used in its own initializer — it does not exist until the "
                     "initializer ends; use a nested 'fn' for recursion", e->namelen, e->name);
            else if (self >= 0)
                diag(cc, e, TC_RULE_DECL_USED_BEFORE_DECLARATION, "'%.*s' is used in its own initializer", e->namelen, e->name);
            else if (declared_later(cc, e->name, e->namelen))
                diag(cc, e, TC_RULE_DECL_USED_BEFORE_DECLARATION, "'%.*s' is used before its declaration", e->namelen, e->name);
            else
                if (attr_of_field_init(cc, e))
                    diag(cc, e, TC_RULE_CLASS_THIS_IN_INITIALIZER, "an attribute initializer cannot use attribute '%.*s'", e->namelen, e->name);
                else diag(cc, e, TC_RULE_TCE001, "unknown identifier '%.*s'", e->namelen, e->name);
        }
        r = P(cc, TCS_ANY);
    }
    return r;
}

/* `TC_E_UNARY` */
static void check_assign_permission(tc_check *cc, tc_expr *e, tc_sem *t, tc_sem *v);

static const char *unary_op_name(tc_token_kind op) {
    switch (op) {
        case TC_TOK_MINUS: return "-";  case TC_TOK_PLUS: return "+";  case TC_TOK_TILDE: return "~";
        case TC_TOK_BANG: return "!";   case TC_TOK_HASH: return "#";
        case TC_TOK_INC: return "++";   case TC_TOK_DEC: return "--";
        default: return NULL;
    }
}

/* The zero-parameter operator method `nm` of a unary or postfix operand: a class or interface (also
 * through a type parameter's bound), or a struct through its prototype. Returns the declared result,
 * stamping the method for codegen, or NULL. `*has_ops` is set when the operand is a type that could
 * declare operators at all, so the caller can tell "no such operator" from "not that kind of value". */
static tc_sem *unary_operator_method(tc_check *cc, tc_expr *e, tc_sem *a, const char *nm, int nl, int *has_ops) {
    *has_ops = 0;
    if ((a->kind == TCS_STRUCT || a->kind == TCS_NOMINAL) && sem_is_value_struct(a) && a->name && a->namelen) {
        tc_sem *m = proto_method_sig(cc, a, nm, nl, 0);
        tc_method *pme = m && m->kind == TCS_FUNCTION ? proto_method_decl(cc, a, nm, nl, 0) : NULL;
        *has_ops = 1;
        if (!pme) return NULL;
        e->rmethod = pme;
        return pme->ngenerics > 0 ? bind_method_generics(cc, e, pme, m, a, NULL, NULL, 0) : m->elem;
    }
    {   /* `T: A | B`: every alternative's operator; a `!` or `#` none declares keeps its built-in meaning */
        int builtin = (nl == 1 && (nm[0] == '!' || nm[0] == '#'));
        tc_sem *us = union_bound_operator(cc, e, a, nm, nl, NULL, NULL, 0, builtin);
        if (us) { *has_ops = 1; return us->kind == TCS_FUNCTION ? us->elem : us; }
    }
    tc_sem *rcv = call_receiver(cc, a, nm, nl);            /* a join offers every member's overloads */
    if (rcv->kind != TCS_NOMINAL && rcv->kind != TCS_JOIN) return NULL;
    tc_decl *rd = rcv->kind == TCS_NOMINAL ? (tc_decl *)rcv->decl : NULL;
    if (rcv->kind == TCS_NOMINAL && (!rd || rd->kind != TC_D_TYPE || !rd->aliased || (rd->aliased->kind != TC_T_CLASS && rd->aliased->kind != TC_T_INTERFACE))) return NULL;
    *has_ops = 1;
    tc_sem *at0[1]; tc_sem *sig = NULL; int outcome = TC_OVL_NONE;
    tc_method *me = resolve_method_overload(cc, rcv, nm, nl, at0, 0, 1, &sig, &outcome);
    if (!me || !sig || sig->nmembers != 0) return NULL;     /* only the binary form exists: no unary operator */
    e->rmethod = me;
    self_call_hidden(cc, e, a, me);
    if (me->ngenerics > 0) return bind_method_generics(cc, e, me, sig, rcv, NULL, NULL, 0);
    { int sd = a->kind == TCS_NAMED ? method_ret_self_depth(me) : 0;   /* `-> Self` through a bound: the type parameter itself */
      if (sd) return self_result_as(cc, a, sd); }
    return sig->elem;
}

/* Does a primitive alternative of a union bound support the built-in unary or postfix operator `uop`? */
int prim_supports_unary(tc_sem *m, const char *uop) {
    if (!m) return 0;
    if (!strcmp(uop, "-")) return is_num(m->kind) && m->kind != TCS_UINT && m->kind != TCS_BYTE;
    if (!strcmp(uop, "+") || !strcmp(uop, "++") || !strcmp(uop, "--")) return is_num(m->kind);
    if (!strcmp(uop, "~")) return is_int(m->kind);
    if (!strcmp(uop, "!")) return m->kind == TCS_BOOL;
    if (!strcmp(uop, "#")) return is_num(m->kind) || m->kind == TCS_BOOL || m->kind == TCS_STRING;
    return 0;
}

/* A unary or postfix operator on a bare type parameter proves nothing (spec 2.6.2): TCE06003 unless a bound
 * or an operator constraint names it. Under a union bound that `union_bound_operator` did not resolve,
 * every alternative must be a primitive with the built-in operator (TCE09032 names the first that is
 * not); a class or interface alternative beside a primitive one is not resolved. */
static int bare_param_operator(tc_check *cc, tc_expr *e, tc_sem *a, const char *uop) {
    if (a->kind != TCS_NAMED || !scope_param_in(cc, a, 0)) return 0;
    tc_sem *bnd = generic_constraint(cc, a);
    if (bnd && bnd->kind == TCS_UNION) {
        for (int i = 0; i < bnd->nmembers; i++) {
            tc_sem *m = bnd->members[i];
            if (prim_supports_unary(m, uop)) continue;
            if (m->kind == TCS_NOMINAL && strcmp(uop, "!") == 0) continue;   /* the truth test of an object */
            char mn[128]; tc_sem_to_string(m, mn, sizeof mn);
            if (m->kind == TCS_NOMINAL && m->decl && nominal_has_method(cc, (tc_decl *)m->decl, uop, (int)strlen(uop), 0))
                diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "operator '%s' of '%s' is not called through the bound of '%.*s': its other alternatives are not all classes or interfaces",
                     uop, mn, a->namelen, a->name);
            else
                diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "operator '%s' is not defined by '%s', an alternative of the bound of '%.*s'", uop, mn, a->namelen, a->name);
            return 1;
        }
        return 0;
    }
    int constrainable = strcmp(uop, "!") != 0 && strcmp(uop, "#") != 0;   /* spec 2.6.4: `!` and `#` are not operator constraints */
    diag(cc, e, TC_RULE_GENERIC_MISSING_OPERATOR_CONSTRAINT, "operator '%s' on type parameter '%.*s' needs a bound%s that provides it", uop, a->namelen, a->name,
         constrainable ? " or an operator constraint" : "");
    return 1;
}

static void check_number_token(tc_check *cc, tc_expr *e, const char *suffixes) {
    switch (e->tok.num_err) {
        case TC_NUM_BAD_SUFFIX:    diag(cc, e, TC_RULE_LITERAL_BAD_SUFFIX, "malformed numeric literal - %s", suffixes); break;
        case TC_NUM_BAD_DIGIT:     diag(cc, e, TC_RULE_LITERAL_BAD_DIGIT, "numeric literal has a digit its base does not have, or no digits"); break;
        case TC_NUM_BAD_SEPARATOR: diag(cc, e, TC_RULE_LITERAL_BAD_SEPARATOR, "an underscore in a numeric literal must stand between two digits"); break;
        default: break;
    }
}

static tc_sem *type_of_unary(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *a = type_of(cc, e->a);
    if (tuple_not_destructured(cc, e->a, a)) return r;
    if (e->op == TC_TOK_BANG && a->kind == TCS_VOID) { cond_operand_ok(cc, e->a, a, "an operand of '!'", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION); return r; }
    if (void_not_a_value(cc, e->a, a, "it cannot be an operand")) return r;
    if (e->op == TC_TOK_MINUS && a->kind == TCS_INT) check_literal_range(cc, e, TCS_INT);
    if (a->kind == TCS_NULLABLE &&                /* arithmetic/bitwise on an un-narrowed nullable → TCE09021 */
        (e->op == TC_TOK_MINUS || e->op == TC_TOK_PLUS || e->op == TC_TOK_TILDE ||
         e->op == TC_TOK_INC || e->op == TC_TOK_DEC || e->op == TC_TOK_HASH)) {   /* `#` of a nullable: the value's text needs the value */
        diag(cc, e, TC_RULE_EXPR_NULLABLE_OPERAND, "unary operator on a nullable value requires a null check first");
        if ((e->op == TC_TOK_INC || e->op == TC_TOK_DEC) && e->a) check_assign_permission(cc, e, a, a);   /* a second rule: the write */
        r = a; return r;
    }
    if (sem_opaque_kind(a) && e->op != TC_TOK_BANG) {
        diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%s' does not apply to an opaque handle", unary_op_name(e->op));
        return P(cc, TCS_ERROR);
    }
    { tc_sem *oc = generic_unary_operator(cc, e, a); if (oc) return oc; }   /* generic operand: the constraint's result */
    {   /* a class, interface, prototype'd struct or bounded type parameter: the zero-parameter operator method */
        const char *uop = unary_op_name(e->op);
        int found = 0;
        if ((e->op == TC_TOK_INC || e->op == TC_TOK_DEC) && e->a) check_assign_permission(cc, e, a, a);   /* a write, like `+=` */
        tc_sem *ur = uop ? unary_operator_method(cc, e, a, uop, (int)strlen(uop), &found) : NULL;
        if (ur) return ur;
        if (found && e->op != TC_TOK_BANG && e->op != TC_TOK_HASH) {   /* the type has methods but not this operator */
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "type '%.*s' does not implement unary operator '%s'", a->namelen, a->name, uop);
            return P(cc, TCS_ERROR);
        }
        if (uop && bare_param_operator(cc, e, a, uop)) {
            if (e->op == TC_TOK_BANG) cond_operand_ok(cc, e->a, a, "an operand of '!'", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);
            return P(cc, TCS_ERROR);
        }
    }
    if (is_enum_sem(a) && e->op != TC_TOK_BANG && e->op != TC_TOK_HASH) {
        tc_sem *backing = enum_backing(cc, a);
        if (!backing || e->op == TC_TOK_INC || e->op == TC_TOK_DEC) {
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%s' does not apply to this enum", unary_op_name(e->op));
            return P(cc, TCS_ERROR);
        }
        a = backing;
    }
    switch (e->op) {
        case TC_TOK_MINUS:
            if (a->kind == TCS_UINT || a->kind == TCS_BYTE) {
                diag(cc, e, TC_RULE_EXPR_UNSIGNED_NEGATION, "Cannot apply unary minus to unsigned type");
                r = a;
            } else if (is_num(a->kind) || unknown_operand(a->kind)) r = a;
            else { diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "unary minus requires a numeric operand"); r = P(cc, TCS_ERROR); }
            break;
        case TC_TOK_PLUS:
            if (is_num(a->kind) || unknown_operand(a->kind)) r = a;
            else { diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "unary plus requires a numeric operand"); r = P(cc, TCS_ERROR); }
            break;
        case TC_TOK_BANG:
            /* `!` answers to exactly the condition rule — bool, object, or nullable object. It used
             * to keep its own operand list, which is how `if s` warned while `!s` errored on the
             * same expression. One predicate now, one answer. */
            r = cond_operand_ok(cc, e->a, a, "an operand of '!'", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION) ? P(cc, TCS_BOOL) : P(cc, TCS_ERROR);
            break;
        case TC_TOK_TILDE:
            if (is_int(a->kind) || unknown_operand(a->kind)) r = a;
            else { diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "'~' requires an integer operand"); r = P(cc, TCS_ERROR); }
            break;
        case TC_TOK_HASH: {                  /* `#x` stringify: a struct/class/interface must implement `fn #()` */
            tc_sem *xb = a->kind == TCS_NULLABLE ? a->elem : a;
            int has_op = 0;
            if (xb->kind == TCS_NOMINAL) {
                tc_decl *xd = (tc_decl *)xb->decl;
                has_op = xd && xd->kind == TC_D_TYPE && xd->aliased &&
                         (xd->aliased->kind == TC_T_CLASS || xd->aliased->kind == TC_T_INTERFACE) &&
                         nominal_has_method(cc, xd, "#", 1, 0);
            }
            if (!has_op && a->kind != TCS_NULL && !has_text_form(cc, xb) &&
                xb->kind != TCS_ANY && xb->kind != TCS_NAMED && xb->kind != TCS_ERROR && xb->kind != TCS_NEVER) {
                char xn[128]; tc_sem_to_string(a, xn, sizeof xn);
                diag(cc, e, TC_RULE_EXPR_NO_SERIALIZATION, "'%s' has no text form: '#' takes a string, a number, a bool, an enum, a string union, null, or a type with 'fn #() -> string'", xn);
            }
            r = P(cc, TCS_STRING); break;
        }
        case TC_TOK_INC: case TC_TOK_DEC:
            if (is_num(a->kind) || unknown_operand(a->kind)) r = a;
            else { diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%s' requires a numeric operand", unary_op_name(e->op)); r = P(cc, TCS_ERROR); }
            break;
        default: r = a; break;
    }
    return r;
}

/* `TC_E_DENULL` */
static tc_sem *type_of_denull(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    if (e->a) { tc_sem *dt0 = type_of(cc, e->a);
        if (void_not_a_value(cc, e->a, dt0, "it cannot be an operand")) return r;
        if (dt0 && dt0->kind == TCS_NULL)               /* flow proves it IS null  */
            diag(cc, e, TC_RULE_TCW072, "'!' on a value that is always null here — this would trap");
        else if (dt0 && dt0->kind != TCS_NULLABLE && dt0->kind != TCS_ANY && dt0->kind != TCS_NAMED && dt0->kind != TCS_ERROR)
            diag(cc, e, TC_RULE_EXPR_UNNECESSARY_DENULL, "unnecessary '!' — the value is never null here"); }
    tc_sem *a = type_of(cc, e->a);
    r = (a->kind == TCS_NULLABLE && !in_optional_chain(e->a)) ? a->elem : a;
    return r;
}

static void check_assign_permission(tc_check *cc, tc_expr *e, tc_sem *t, tc_sem *v);

/* `TC_E_POSTOP`: `a++` / `a--` → the operand's type; a write, so the same permission rules as `+=` */
static tc_sem *type_of_postop(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    r = e->a ? type_of(cc, e->a) : P(cc, TCS_ANY);
    if (e->a) check_assign_permission(cc, e, r, r);
    if (r->kind == TCS_NULLABLE)                /* `x++` on an un-narrowed nullable → TCE09021 */
        diag(cc, e, TC_RULE_EXPR_NULLABLE_OPERAND, "postfix operator cannot be applied to an un-narrowed nullable value");
    else if (e->a) {                            /* a class, interface or prototype'd struct: its `++` / `--` method */
        const char *uop = e->op == TC_TOK_INC ? "++" : "--";
        int found = 0;
        { tc_sem *oc = generic_unary_operator(cc, e, r); if (oc) return oc; }   /* generic operand: the constraint's result */
        tc_sem *ur = unary_operator_method(cc, e, r, uop, 2, &found);
        if (ur) return ur;
        if (found) {
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "type '%.*s' does not implement operator '%s'", r->namelen, r->name, uop);
            return P(cc, TCS_ERROR);
        }
        if (bare_param_operator(cc, e, r, uop)) return P(cc, TCS_ERROR);
        if (is_enum_sem(r)) {
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%s' does not apply to an enum", uop);
            return P(cc, TCS_ERROR);
        }
        if (!is_num(r->kind) && !unknown_operand(r->kind)) {
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%s' requires a numeric operand", uop);
            return P(cc, TCS_ERROR);
        }
    }
    return r;
}

static int coalesce_nonnull(tc_sem *t) {
    switch (t->kind) {
        case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_F32: case TCS_F64:
        case TCS_BOOL: case TCS_STRING: case TCS_ARRAY: case TCS_TUPLE:
        case TCS_FUNCTION: case TCS_STRUCT: case TCS_NOMINAL: case TCS_JOIN: return 1;
        default: return 0;
    }
}

static tc_sem *coalesce_struct_join(tc_check *cc, tc_sem *a, tc_sem *b) {
    tc_sem *left = a->kind == TCS_NULLABLE ? a->elem : a;
    tc_sem *right = b->kind == TCS_NULLABLE ? b->elem : b;
    if (left->kind == TCS_STRUCT && right->kind == TCS_STRUCT) {
        tc_sem *result = tc_sem_struct_common_prefix(cc->sem, left, right);
        if (result->kind != TCS_ERROR && (a->kind == TCS_NULLABLE || b->kind == TCS_NULLABLE))
            result = tc_sem_nullable(cc->sem, result);
        return result;
    }
    return join_types(cc, a, b);
}

static tc_sem *coalesce_struct_result(tc_check *cc, tc_sem *base, tc_expr *e, tc_sem *actual);

static void coalesce_struct_returns(tc_check *cc, tc_sem *base, tc_stmt *s, tc_sem **result) {
    if (!s) return;
    if (s->kind == TC_S_RETURN) {
        tc_sem *part = s->expr ? coalesce_struct_result(cc, base, s->expr, type_of(cc, s->expr)) : P(cc, TCS_ERROR);
        *result = *result ? coalesce_struct_join(cc, *result, part) : part;
        return;
    }
    for (int i = 0; i < s->nstmts; i++) {
        if (!flow_reachable(cc, s->stmts[i]->flow)) break;
        coalesce_struct_returns(cc, base, s->stmts[i], result);
    }
    coalesce_struct_returns(cc, base, s->then_s, result);
    coalesce_struct_returns(cc, base, s->else_s, result);
    coalesce_struct_returns(cc, base, s->init, result);
    for (int i = 0; i < s->nscases; i++) coalesce_struct_returns(cc, base, s->scases[i].body_block, result);
}

/* Inspect only result construction paths; typed values retain their declared ordered layout. */
static tc_sem *coalesce_struct_result(tc_check *cc, tc_sem *base, tc_expr *e, tc_sem *actual) {
    if (e && e->kind == TC_E_IF && e->b && e->c) {
        tc_sem *left = coalesce_struct_result(cc, base, e->b, type_of(cc, e->b));
        tc_sem *right = coalesce_struct_result(cc, base, e->c, type_of(cc, e->c));
        return coalesce_struct_join(cc, left, right);
    }
    if (e && (e->kind == TC_E_MATCH || e->kind == TC_E_SELECT) && e->ncases) {
        tc_sem *result = NULL;
        for (int i = 0; i < e->ncases; i++) {
            tc_expr *body = e->cases[i].body;
            if (!body) continue;
            tc_sem *part = coalesce_struct_result(cc, base, body, type_of(cc, body));
            result = result ? coalesce_struct_join(cc, result, part) : part;
        }
        if (result) return result;
    }
    if (e && e->kind == TC_E_DO && e->block) {
        tc_sem *result = NULL;
        coalesce_struct_returns(cc, base, e->block, &result);
        if (result) return result;
    }
    if (e && e->kind == TC_E_LETIN && e->a)
        return coalesce_struct_result(cc, base, e->a, type_of(cc, e->a));
    if (e && e->kind == TC_E_STRUCT && actual->kind != TCS_ERROR && assignable_ctx(cc, e, actual, base))
        return base;
    return coalesce_struct_join(cc, base, actual);
}

static int mixed_coalesce_child(tc_token_kind op, const tc_expr *child) {
    if (!child || child->paren || child->kind != TC_E_BINARY) return 0;
    if (op == TC_TOK_COALESCE)
        return child->op == TC_TOK_ANDAND || child->op == TC_TOK_OROR;
    return (op == TC_TOK_ANDAND || op == TC_TOK_OROR) && child->op == TC_TOK_COALESCE;
}

/* `TC_E_BINARY` */
static tc_sem *type_of_binary(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *a, *b;
    if (mixed_coalesce_child(e->op, e->a) || mixed_coalesce_child(e->op, e->b))
        diag(cc, e, TC_RULE_EXPR_MIXED_COALESCE, "parentheses are required when mixing '?\?' with '&&' or '||'");
    /* `a && b` / `a || b` short-circuit, so the RHS is only reached when the LHS
     * decided — type it under that knowledge: `x != null && x.f > 0`. */
    if (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR) {
        /* The binder already put the RHS on the edge where the LHS decided, so
         * typing it needs no narrowing setup at all. Both sides are truth-tested,
         * so both answer to the condition rule. */
        a = type_of(cc, e->a);
        b = type_of(cc, e->b);
        cond_operand_ok(cc, e->a, a, e->op == TC_TOK_ANDAND ? "an operand of '&&'" : "an operand of '||'", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);
        cond_operand_ok(cc, e->b, b, e->op == TC_TOK_ANDAND ? "an operand of '&&'" : "an operand of '||'", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);
    } else if (e->op == TC_TOK_COALESCE) {
        a = type_of(cc, e->a);
        void *saved_lambda = cc->lam_expected, *saved_join = cc->join_expected; const void *saved_hint = cc->join_hint_node;
        cc->expect_node = e->b; cc->expect_type = a;
        if (a->kind == TCS_NULLABLE && e->b) {
            if (a->elem->kind == TCS_FUNCTION && e->b->kind == TC_E_LAMBDA) cc->lam_expected = a->elem;
            if (joins_branches(e->b)) { cc->join_expected = a->elem; cc->join_hint_node = e->b; }
        }
        b = type_of(cc, e->b);
        cc->lam_expected = saved_lambda; cc->join_expected = saved_join; cc->join_hint_node = saved_hint;
    } else {
        a = type_of(cc, e->a);
        int onl; const char *onm = tc_op_method_name(e->op, &onl);
        if (onm) fn_args_context(cc, e, a, onm, onl, &e->b, 1);
        b = type_of(cc, e->b);
    }
    /* One site covers every binary operator. Concat was the hole that mattered: `+` with a
     * string operand returned string for ANY other operand, so `"s" + voidCall()` typed
     * clean and died in IR validation. */
    int logical = e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR;   /* the condition rule has named a void operand */
    if (logical && (a->kind == TCS_VOID || b->kind == TCS_VOID)) return P(cc, TCS_ERROR);
    if (void_not_a_value(cc, e->a, a, "it cannot be an operand") |
        void_not_a_value(cc, e->b, b, "it cannot be an operand")) return P(cc, TCS_ERROR);
    if (tuple_not_destructured(cc, e->a, a) | tuple_not_destructured(cc, e->b, b)) return P(cc, TCS_ERROR);
    if (a->kind == TCS_ERROR || b->kind == TCS_ERROR) return P(cc, TCS_ERROR);
    if (a->kind == TCS_STRUCT && a->name && a->namelen) {   /* `v1 + v2` via a named struct's `prototype` operator */
        const char *opn = NULL;
        /* TC_OP_SHR is a synthetic AST operator, not a lexical token. */
        switch ((int)e->op) {
            case TC_TOK_PLUS: opn = "+"; break;  case TC_TOK_MINUS: opn = "-"; break;
            case TC_TOK_STAR: opn = "*"; break;  case TC_TOK_SLASH: opn = "/"; break;
            case TC_TOK_PERCENT: opn = "%"; break;
            case TC_TOK_AMP: opn = "&"; break;   case TC_TOK_PIPE: opn = "|"; break;
            case TC_TOK_CARET: opn = "^"; break; case TC_TOK_SHL: opn = "<<"; break;
            case TC_OP_SHR: opn = ">>"; break;
            case TC_TOK_LT: opn = "<"; break;    case TC_TOK_GT: opn = ">"; break;
            case TC_TOK_LE: opn = "<="; break;   case TC_TOK_GE: opn = ">="; break;
            default: break;
        }
        if (opn) {                                    /* the one-operand form: a unary `-()` is not a binary minus */
            tc_sem *m = proto_method_arity(cc, a, opn, (int)strlen(opn), 1);
            if (m && m->kind == TCS_FUNCTION) {
                tc_method *pme = proto_method_decl(cc, a, opn, (int)strlen(opn), 1);
                e->rmethod = pme;
                int own = pme && pme->ngenerics > 0;                /* `fn *<U>(o: U)`: the operand binds the operator's own type parameters */
                if (!(own && mentions_method_generic(m->members[0], pme)) && !arg_fits(cc, e->b, b, m, 0)) {   /* spec 2.8.1: the right operand fits the parameter */
                    diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator '%s' of struct '%.*s' does not accept the right operand type", opn, a->namelen, a->name);
                    diag_explain(cc, b, m->members[0]);
                }
                r = own ? bind_method_generics(cc, e, pme, m, a, &e->b, &b, 1) : m->elem;
                return r;
            }
            diag(cc, e, e->op == TC_TOK_LT || e->op == TC_TOK_GT || e->op == TC_TOK_LE || e->op == TC_TOK_GE ? TC_RULE_EXPR_BAD_OPERAND :
                 e->op == TC_TOK_PLUS ? TC_RULE_EXPR_BAD_OPERAND : TC_RULE_EXPR_BAD_OPERAND, "struct '%.*s' does not implement operator '%s'", a->namelen, a->name, opn);
            return P(cc, TCS_ERROR);
        }
    }
    {   tc_sem *ab = a->kind == TCS_NULLABLE ? a->elem : a, *bb = b->kind == TCS_NULLABLE ? b->elem : b;
        if ((sem_opaque_kind(ab) || sem_opaque_kind(bb)) && e->op != TC_TOK_EQ && e->op != TC_TOK_NE &&
            e->op != TC_TOK_ANDAND && e->op != TC_TOK_OROR && e->op != TC_TOK_COALESCE) {
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "operator does not apply to an opaque handle: a handle takes only '==' and '!='");
            return P(cc, TCS_ERROR);
        }
    }
    /* an arithmetic / ordering / bitwise operator on an un-narrowed nullable → TCE09021
     * (`==`/`!=` null checks, `&&`/`||`, and `??` are exempt) */
    int null_operand = e->op != TC_TOK_EQ && e->op != TC_TOK_NE && e->op != TC_TOK_ANDAND &&
        e->op != TC_TOK_OROR && e->op != TC_TOK_COALESCE &&
        (a->kind == TCS_NULLABLE || b->kind == TCS_NULLABLE);
    if (null_operand)
        diag(cc, e, TC_RULE_EXPR_NULLABLE_OPERAND, "operator on a nullable value requires a null check first");
    tc_sem *ov = try_operator(cc, e, null_operand && a->kind == TCS_NULLABLE ? a->elem : a,
                              null_operand && b->kind == TCS_NULLABLE ? b->elem : b, e->op);      /* class operator overload (by right operand) */
    if (ov) { r = ov; return r; }
    if ((e->op == TC_TOK_PLUS || e->op == TC_TOK_MINUS || e->op == TC_TOK_STAR ||
         e->op == TC_TOK_SLASH || e->op == TC_TOK_PERCENT || e->op == TC_TOK_AMP || e->op == TC_TOK_PIPE ||
         e->op == TC_TOK_CARET || e->op == TC_TOK_SHL || e->op == TC_OP_SHR) && a->kind == TCS_NOMINAL) {
        tc_decl *ad = (tc_decl *)a->decl;            /* a class/interface without this operator (try_operator
                                                     * already handled overloaded ones) → TCE09019 */
        if (ad && ad->kind == TC_D_TYPE && ad->aliased &&
            (ad->aliased->kind == TC_T_CLASS || ad->aliased->kind == TC_T_INTERFACE)) {
            if (e->op == TC_TOK_PLUS && joins_text(b))
                diag(cc, e, TC_RULE_EXPR_BAD_CONCATENATION, "'%.*s' has no text form: a string is joined with a string, a number, a bool, an enum or a string union", a->namelen, a->name);
            else diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "type '%.*s' does not implement this operator", a->namelen, a->name);
            r = P(cc, TCS_ERROR); return r;
        }
    }
    int unwrapped = null_operand && e->op != TC_TOK_LT && e->op != TC_TOK_GT && e->op != TC_TOK_LE && e->op != TC_TOK_GE;
    if (unwrapped) {
        if (a->kind == TCS_NULLABLE) a = a->elem;
        if (b->kind == TCS_NULLABLE) b = b->elem;
    }
    switch (e->op) {
        case TC_TOK_PLUS: case TC_TOK_MINUS: case TC_TOK_STAR:
        case TC_TOK_SLASH: case TC_TOK_PERCENT:
            r = check_arith(cc, e, a, b); break;
        case TC_TOK_AMP: case TC_TOK_PIPE: case TC_TOK_CARET: case TC_TOK_SHL:
            r = check_bitwise(cc, e, a, b); break;
        case TC_TOK_LT: case TC_TOK_GT: case TC_TOK_LE: case TC_TOK_GE:
        case TC_TOK_EQ: case TC_TOK_NE:
            r = check_compare(cc, e, a, b); break;
        case TC_TOK_ANDAND: case TC_TOK_OROR: {  /* truthy in, BOOL out:
                                                  * operands truthiness-test as in TS, the
                                                  * result is always plain bool; `??` is the one
                                                  * value-selecting operator. Matches the reference. */
#define TRUTHY_OPERAND(k) ((k) == TCS_BOOL || (k) == TCS_NULLABLE || (k) == TCS_NULL || is_num(k) || \
                    (k) == TCS_STRING || (k) == TCS_ARRAY || (k) == TCS_STRUCT || \
                    (k) == TCS_NOMINAL || (k) == TCS_FUNCTION)
            if ((!TRUTHY_OPERAND(a->kind) && !unknown_operand(a->kind)) ||
                (!TRUTHY_OPERAND(b->kind) && !unknown_operand(b->kind)))
                diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "logical operator requires a truthiness-testable operand");
#undef TRUTHY_OPERAND
            r = P(cc, TCS_BOOL); break;
        }
        case TC_TOK_COALESCE: {
            if (coalesce_nonnull(a)) {
                diag(cc, e, TC_RULE_EXPR_UNNECESSARY_COALESCE, "unnecessary '?\?' - the left operand cannot be null");
                r = a; break;
            }
            if (a->kind == TCS_NEVER) { r = a; break; }
            if (a->kind == TCS_NULL) { r = b; e->empty_lit = untyped_empty(e->b); break; }   /* `null ?? d` is always d. Reachable now that
                                                         * flow analysis can prove a value IS null —
                                                         * `if x == null { } else { return }` leaves the
                                                         * bare null type below the if. */
            tc_sem *base = (a->kind == TCS_NULLABLE) ? a->elem : a;
            if (base->kind == TCS_STRUCT) {
                r = coalesce_struct_result(cc, base, e->b, b);
                if (r->kind == TCS_ERROR) {
                    if (join_unknown(cc, base) || join_unknown(cc, b)) r = P(cc, TCS_ANY);
                    else diag(cc, e, TC_RULE_EXPR_NO_COMMON_TYPE, "'?\?' operands have no common type");
                }
                break;
            }
            tc_sem *ad = num_literal_join(e->a, base, e->b, b);              /* `x ?? 0` — the literal adapts to x's type */
            if (ad) check_literal_range(cc, e->b, ad->kind);
            if (!ad && b->kind != TCS_ERROR && e->b &&
                (joins_branches(e->b) || e->b->kind == TC_E_STRUCT ||
                 e->b->kind == TC_E_DO || e->b->kind == TC_E_LETIN || e->b->kind == TC_E_LAMBDA)) {
                tc_sem *want = b->kind == TCS_NULLABLE ? tc_sem_nullable(cc->sem, base) : base;
                if (assignable_ctx(cc, e->b, b, want)) ad = want;
            }
            if (ad) r = ad;
            else if (untyped_empty(e->b) && base->kind == TCS_ARRAY && assignable_ctx(cc, e->b, b, base)) {   /* `xs ?? []` */
                r = base;
                if (untyped_empty(e->a)) e->empty_lit = untyped_empty(e->a);
            }
            else if (untyped_empty(e->a) && b->kind == TCS_ARRAY && assignable_ctx(cc, e->a, a, tc_sem_nullable(cc->sem, b))) r = b;
            else {
                r = join_types(cc, base, b);
                if (r->kind == TCS_ERROR) { tc_sem *ci = join_nominals(cc, base, b); if (ci) r = ci; }   /* `dog? ?? cat`: their common interface */
                tc_sem *payload = r->kind == TCS_NULLABLE ? r->elem : r;
                if (payload->kind == TCS_STRUCT && payload->nmembers == 0) r = P(cc, TCS_ERROR);
                if (r->kind == TCS_ERROR) {
                    if (join_unknown(cc, base) || join_unknown(cc, b)) r = P(cc, TCS_ANY);
                    else diag(cc, e, TC_RULE_EXPR_NO_COMMON_TYPE, "'?\?' operands have no common type");
                }
            }
            break;
        }
        default:
            r = (e->op == TC_OP_SHR) ? check_bitwise(cc, e, a, b) : a;
            break;
    }
    if (unwrapped) r = P(cc, TCS_ERROR);
    return r;
}

/* Targets that are not assignable at all, whatever their type: an element of a `string` (immutable),
 * a read-only property such as `a.length`, and a literal. */
static void check_assign_target_shape(tc_check *cc, tc_expr *e) {
    if (e->a && e->a->kind == TC_E_INDEX && e->a->a) {     /* `s[i] = v` on a STRING: immutable (was a segv) */
        tc_sem *ib = type_of(cc, e->a->a);
        if (ib && (ib->kind == TCS_NULLABLE ? ib->elem : ib)->kind == TCS_STRING)
            diag(cc, e, TC_RULE_INDEX_IMMUTABLE_STRING, "strings are immutable — index assignment is not allowed");
    }
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a &&    /* `a.length = n`: read-only property */
        e->a->namelen == 6 && memcmp(e->a->name, "length", 6) == 0) {
        tc_sem *ib = type_of(cc, e->a->a);
        if (ib && (ib->kind == TCS_NULLABLE ? ib->elem : ib)->kind == TCS_ARRAY)
            diag(cc, e, TC_RULE_MEMBER_READ_ONLY, "'length' is read-only — use resize()");
    }
    if (e->a && (e->a->kind == TC_E_INT || e->a->kind == TC_E_FLOAT || e->a->kind == TC_E_STR ||
                 e->a->kind == TC_E_BOOL || e->a->kind == TC_E_NULL))   /* `10 = 5` — non-lvalue target */
        diag(cc, e, TC_RULE_ASSIGN_NOT_A_TARGET, "cannot assign to a literal value");
    /* Nothing to clear on a write. `s->type` is the DECLARED type and is never
     * rewritten, and the assignment node the binder placed here is what both
     * resets the narrowing and resurrects a moved value (ml_assign). */
}

/* May this target be WRITTEN here? A fixed binding or a `let const` class attribute outside the constructor
 * of the object under construction (assign.const), a place read through a const reference
 * (mutability.const-write), a target that is not a storage location at all. */
static void check_assign_permission(tc_check *cc, tc_expr *e, tc_sem *t, tc_sem *v) {
    if (e->a && e->a->kind == TC_E_IDENT && cc->scope) {   /* `=` AND compound `+=` etc. */
        int cap; tc_sym *s = lookup_capture(cc->scope, e->a->name, e->a->namelen, &cap);
        if (cap)                /* assigning to a variable captured from an enclosing function */
            diag(cc, e, TC_RULE_FUNCTION_CAPTURED_ASSIGNMENT, "cannot assign to captured variable '%.*s'", e->a->namelen, e->a->name);
        else if (s && s->is_iter)    /* a foreach iterator variable is immutable */
            diag(cc, e, TC_RULE_ASSIGN_IMMUTABLE, "cannot assign to iterator variable '%.*s'", e->a->namelen, e->a->name);
        else if (s && s->fixed)
            diag(cc, e, TC_RULE_ASSIGN_CONST, "cannot assign to const '%.*s'", e->a->namelen, e->a->name);
    }
    /* a `let const` class attribute is writable only by the constructor of the object under
     * construction — `this.c = v` inside init; */
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a && !const_attr_write_allowed(cc, e->a->a)) {
        tc_sem *rcv = type_of(cc, e->a->a);
        if (rcv && rcv->kind == TCS_NULLABLE) rcv = rcv->elem;
        tc_decl *rd = (rcv && rcv->kind == TCS_NOMINAL) ? (tc_decl *)rcv->decl : NULL;
        if (rd && rd->kind == TC_D_TYPE && rd->aliased)
            for (int a = 0; a < rd->aliased->nattrs; a++)
                if (rd->aliased->attrs[a].is_const && !rd->aliased->attrs[a].is_static &&   /* static const: TCE196 owns it */
                    name_eq(rd->aliased->attrs[a].name, rd->aliased->attrs[a].namelen, e->a->name, e->a->namelen)) {
                    diag(cc, e, TC_RULE_ASSIGN_CONST, "cannot assign to const attribute '%.*s' - const attributes can only be assigned in init()",
                         e->a->namelen, e->a->name);
                    break;
                }
    }
    /* a static attribute written from outside its class, or by `++`/`--` anywhere: an assignment inside the class
     * is the declaration pass's */
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a) {
        tc_sem *rcv = type_of(cc, e->a->a);
        tc_decl *rd = (rcv && rcv->kind == TCS_NOMINAL) ? (tc_decl *)rcv->decl : NULL;
        tc_sem *self = (tc_sem *)cc->this_type;
        if (rd && rd->kind == TC_D_TYPE && rd->aliased && rd->aliased->kind == TC_T_CLASS && (e->kind != TC_E_ASSIGN || !(self && self->decl == rd)))
            for (int a = 0; a < rd->aliased->nattrs; a++)
                if (rd->aliased->attrs[a].is_static &&
                    name_eq(rd->aliased->attrs[a].name, rd->aliased->attrs[a].namelen, e->a->name, e->a->namelen)) {
                    diag(cc, e, TC_RULE_ASSIGN_CONST, "cannot assign to static attribute '%.*s' - its class gives it its one value",
                         e->a->namelen, e->a->name);
                    break;
                }
    }
    if (e->a && (e->a->kind == TC_E_MEMBER || e->a->kind == TC_E_INDEX) && sem_readonly(type_of(cc, e->a->a)))
        diag(cc, e, TC_RULE_MUTABILITY_CONST_WRITE, "cannot write through a const reference");
    if (e->a && e->a->kind != TC_E_IDENT && e->a->kind != TC_E_MEMBER && e->a->kind != TC_E_INDEX &&
        e->a->kind != TC_E_INT && e->a->kind != TC_E_FLOAT && e->a->kind != TC_E_STR &&
        e->a->kind != TC_E_BOOL && e->a->kind != TC_E_NULL)   /* call/new/unary/binary/cast LHS → TCE190 */
        diag(cc, e, TC_RULE_ASSIGN_NOT_A_TARGET, "assignment target is not an lvalue");

}

/* `TC_E_ASSIGN` */
/* the binary operator a compound assignment applies, or 0 */
static tc_token_kind compound_base_op(tc_token_kind op) {
    switch ((int)op) {
        case TC_TOK_PLUS_ASSIGN: return TC_TOK_PLUS;       case TC_TOK_MINUS_ASSIGN: return TC_TOK_MINUS;
        case TC_TOK_STAR_ASSIGN: return TC_TOK_STAR;       case TC_TOK_SLASH_ASSIGN: return TC_TOK_SLASH;
        case TC_TOK_PERCENT_ASSIGN: return TC_TOK_PERCENT; case TC_TOK_AMP_ASSIGN: return TC_TOK_AMP;
        case TC_TOK_PIPE_ASSIGN: return TC_TOK_PIPE;       case TC_TOK_CARET_ASSIGN: return TC_TOK_CARET;
        case TC_TOK_SHL_ASSIGN: return TC_TOK_SHL;         case TC_TOK_SHR_ASSIGN: return TC_OP_SHR;
        default: return (tc_token_kind)0;
    }
}

/* The name an index diagnostic gives its receiver: a class or interface by its name, a join written out. */
static const char *index_recv_name(tc_sem *b, char *buf, int cap) {
    if (b->kind == TCS_NOMINAL && b->name) snprintf(buf, (size_t)cap, "%.*s", b->namelen, b->name);
    else tc_sem_to_string(b, buf, (size_t)cap);
    return buf;
}

static void index_store_call(tc_check *cc, tc_expr *e, tc_sem *ib, tc_expr *ix, tc_expr *val, tc_sem *vt) {
    int n = ix->nlist > 8 ? 8 : ix->nlist;
    int rev = ix->nlist == 1 && ix->list[0] && ix->list[0]->kind == TC_E_UNARY && ix->list[0]->op == TC_TOK_MINUS;
    tc_sem *rwm = rev && ib->kind == TCS_NOMINAL ? member_type(cc, NULL, ib, "[-]=", 4) : NULL;
    const char *wop = rwm && rwm->kind == TCS_FUNCTION ? "[-]=" : "[]=";
    int wol = (int)strlen(wop);
    tc_sem *m = member_type(cc, NULL, ib, wop, wol);
    if (!m || m->kind != TCS_FUNCTION) {
        char rn[128];
        diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "'%s' has no '%s' operator: it cannot be assigned through an index", index_recv_name(ib, rn, sizeof rn), wop);
        return;
    }
    tc_expr *wargs[9]; tc_sem *wat[9];
    for (int i = 0; i < n; i++) { wargs[i] = wol == 4 ? ix->list[i]->a : ix->list[i]; wat[i] = type_of(cc, wargs[i]); }
    wargs[n] = val; wat[n] = vt;
    tc_sem *wsig = resolve_method_call(cc, e, ib, wop, wol, wargs, wat, n + 1, 1);
    if (!wsig) proto_operator_call(cc, e, ib, wop, wol, wargs, wat, n + 1);
    else if (e->rmethod && ((tc_method *)e->rmethod)->ngenerics > 0)
        bind_method_generics(cc, e, (tc_method *)e->rmethod, wsig, ib, wargs, wat, n + 1);
}

/* The receiver whose `[]=` an index store calls: a type parameter stores through its bound. */
static tc_sem *index_store_receiver(tc_check *cc, tc_sem *ib) {
    if (!ib || ib->kind != TCS_NAMED || !scope_param_in(cc, ib, 0)) return ib;
    tc_sem *rb = call_receiver(cc, ib, "[]=", 3);
    return rb != ib && rb->kind == TCS_NOMINAL ? rb : ib;
}

static void step_index_store(tc_check *cc, tc_expr *e, tc_sem *res) {
    tc_expr *ix = e->a;
    if ((e->op != TC_TOK_INC && e->op != TC_TOK_DEC) || !ix || ix->kind != TC_E_INDEX || !ix->rmethod || res->kind == TCS_ERROR) return;
    tc_sem *ib = index_store_receiver(cc, type_of(cc, ix->a));
    if (ib->kind != TCS_NOMINAL && !(ib->kind == TCS_STRUCT && ib->name && ib->namelen)) return;
    tc_expr *nodes = (tc_expr *)tc_arena_alloc(cc->scratch, 2 * sizeof(tc_expr)); memset(nodes, 0, 2 * sizeof(tc_expr));
    tc_expr *st = &nodes[0], *val = &nodes[1];
    val->kind = e->kind; val->op = e->op; val->a = ix; val->sem = res; val->line = e->line; val->col = e->col; val->tok = e->tok;
    st->kind = TC_E_ASSIGN; st->op = TC_TOK_ASSIGN; st->a = ix; st->b = val; st->sem = res;
    st->line = e->line; st->col = e->col; st->tok = e->tok;
    index_store_call(cc, st, ib, ix, val, res);
    e->rstore = st;
}

static tc_sem *type_of_assign(tc_check *cc, tc_expr *e) {
    check_assign_target_shape(cc, e);
    if (e->a && in_optional_chain(e->a))             /* spec 2.9.24: `n?.x = 6` has no target when n is null */
        diag(cc, e, TC_RULE_ASSIGN_NOT_A_TARGET, "an optional chain is not an assignment target: test for null first and assign through the value");
    const void *outer_index = cc->assign_index, *outer_value = cc->assign_value, *outer_target = cc->assign_target;
    int outer_setter = cc->assign_setter;
    cc->assign_index = e->a && e->a->kind == TC_E_INDEX ? e->a : NULL;
    cc->assign_value = cc->assign_index && e->op == TC_TOK_ASSIGN ? e->b : NULL;
    cc->assign_setter = 0;
    cc->assign_target = e->op == TC_TOK_ASSIGN ? e->a : NULL;
    tc_sem *t = type_of(cc, e->a);
    int setter = cc->assign_setter;
    cc->assign_index = outer_index; cc->assign_value = outer_value; cc->assign_setter = outer_setter; cc->assign_target = outer_target;
    tc_sem *dt = t;            /* the slot's DECLARED type (spec 2.9.24, 3.5): a store is checked against it, never against
                                * the narrowed type `t`, which only describes the read. `x = null` inside `if x != null` is
                                * legal, and `x op= e` reads the narrowed `x` but stores `x op e` into the declared slot */
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a && e->a->a->kind == TC_E_THIS && e->a->flow) {
        tc_sem *bt = type_of(cc, e->a->a);
        tc_sem *mt = bt ? member_type(cc, NULL, bt, e->a->name, e->a->namelen) : NULL;
        if (mt && mt->kind != TCS_ERROR) dt = mt;
    }
    if (e->a && e->a->kind == TC_E_IDENT && cc->scope) {
        tc_sym *ds = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        if (ds && ds->type) dt = (tc_sem *)(ds->decl_type ? ds->decl_type : ds->type);
    }
    if (e->op == TC_TOK_ASSIGN) t = dt;
    else {                                           /* `a op= b` is `a = a op b`: `b` is the operand of the same operator */
        int onl; const char *onm = tc_op_method_name(compound_base_op(e->op), &onl);
        if (onm) fn_args_context(cc, e, t, onm, onl, &e->b, 1);
    }
    if (e->op == TC_TOK_ASSIGN || !e->b || !e->b->fn_want) { cc->expect_node = e->b; cc->expect_type = t; }
    tc_sem *v = type_of(cc, e->b);
    check_assign_permission(cc, e, t, v);
    int op_handled = 0;        /* `a op= b` is `a = a op b` (spec 2.9.19): on a class, interface, prototype'd struct or type
                                * parameter the operator method is resolved as for `a op b`, stamped on the built node `e->c`
                                * (codegen calls it on the target loaded once), and its result must store back into the target */
    tc_sem *tb = t->kind == TCS_NULLABLE ? t->elem : t;   /* a nullable target: the operator rules report the missing null check */
    tc_token_kind base = e->op != TC_TOK_ASSIGN ? compound_base_op(e->op) : (tc_token_kind)0;
    tc_sem *ib = base && e->a && e->a->kind == TC_E_INDEX && e->a->a ? index_store_receiver(cc, type_of(cc, e->a->a)) : NULL;
    if (ib && (ib->kind == TCS_NOMINAL || (ib->kind == TCS_STRUCT && ib->name && ib->namelen))) {
        /* `obj[i, j] op= v` is `obj[i, j] = obj[i, j] op v`: `[]` typed the target (stamped on the index node), the
         * operator applies to it, and `[]=` (`[-]=` for a reverse index) takes the result as its value; the setter is
         * stamped on the assignment node */
        if (!e->c) {
            tc_expr *bin = (tc_expr *)tc_arena_alloc(cc->scratch, sizeof(tc_expr)); memset(bin, 0, sizeof(*bin));
            bin->kind = TC_E_BINARY; bin->op = base; bin->a = e->a; bin->b = e->b;
            bin->line = e->line; bin->col = e->col; bin->tok = e->tok;
            e->c = bin;
        }
        index_store_call(cc, e, ib, e->a, e->c, type_of(cc, e->c));
        op_handled = 1;
    } else if (base &&
        (t->kind == TCS_NULLABLE || tb->kind == TCS_NOMINAL || tb->kind == TCS_NAMED || tb->kind == TCS_STRING ||
         (tb->kind == TCS_STRUCT && tb->name && tb->namelen))) {
        {
            if (!e->c) {
                tc_expr *bin = (tc_expr *)tc_arena_alloc(cc->scratch, sizeof(tc_expr)); memset(bin, 0, sizeof(*bin));
                bin->kind = TC_E_BINARY; bin->op = base; bin->a = e->a; bin->b = e->b;
                bin->line = e->line; bin->col = e->col; bin->tok = e->tok;
                e->c = bin;
            }
            tc_sem *rt = type_of(cc, e->c);
            if (rt->kind != TCS_ERROR && !(assignable_ctx(cc, e->c, rt, dt) && (!names_scope_param(cc, dt, 0) || strict_generic_ret(cc, e->c, rt, dt)))) {
                diag(cc, e, TC_RULE_TYPE_MISMATCH, "the operator's result is not assignable back to the assignment target"); diag_explain(cc, rt, dt);
            }
            op_handled = 1;
        }
    } else if (base && is_num(t->kind)) {                  /* a number: the operator's own rules, then its result stores back */
        tc_expr bin = *e;
        bin.kind = TC_E_BINARY; bin.op = base;
        tc_sem *rt = P(cc, TCS_ERROR);
        if (v->kind == TCS_NULLABLE)
            diag(cc, e, TC_RULE_EXPR_NULLABLE_OPERAND, "operator on a nullable value requires a null check first");
        else rt = base == TC_TOK_PLUS || base == TC_TOK_MINUS || base == TC_TOK_STAR || base == TC_TOK_SLASH || base == TC_TOK_PERCENT
                   ? check_arith(cc, &bin, t, v) : check_bitwise(cc, &bin, t, v);
        if (rt->kind != TCS_ERROR && rt->kind != TCS_ANY && rt->kind != TCS_NEVER && rt->kind != t->kind) {
            diag(cc, e, TC_RULE_TYPE_MISMATCH, "the operator's result is not assignable back to the assignment target"); diag_explain(cc, rt, t);
        }
        op_handled = 1;
    }
    if (!op_handled && !setter && !assignable_ctx(cc, e->b, v, t)) { diag(cc, e, fit_code(cc, e->b, v, t, TC_RULE_TYPE_MISMATCH), "value not assignable to assignment target"); diag_explain(cc, v, t); }
    return dt;
}

/* `TC_E_CAST` */
/* A class / interface / variant — a heap OBJECT, never interchangeable with a number or an array.
 *
 * The cast checks below cannot ask `!unknown_operand(kind)` about these: that predicate is true for
 * EVERY nominal (it is the escape hatch for classes, whose operators a prototype may supply), so it
 * contradicted the very kinds the "class ↔ array" rule names — making that rule dead code that had
 * never once fired. `C as int[]`, `int as C` and `int as V` all compiled silently; the reference
 * rejects all three ("Invalid cast from 'C' to 'int[]'"). Asking the DECL kind instead is precise,
 * and deliberately leaves the other nominals alone: an enum encodes to an integer, so `Color as int`
 * stays legal, and opaque handles keep their own FFI rules. */
static int sem_is_object_nominal(tc_sem *s) {
    if (!s || s->kind != TCS_NOMINAL) return 0;
    const tc_decl *d = (const tc_decl *)s->decl;
    return d && d->kind == TC_D_TYPE && d->aliased &&
           (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_INTERFACE ||
            d->aliased->kind == TC_T_VARIANT);
}

typedef enum { CAST_OTHER, CAST_NUM, CAST_BOOL, CAST_ENUM, CAST_STR, CAST_ARRAY, CAST_OBJ, CAST_STRUCT, CAST_TUPLE, CAST_FN, CAST_OPAQUE } cast_family;

static cast_family cast_family_of(tc_sem *s) {
    if (is_num(s->kind)) return CAST_NUM;
    switch (s->kind) {
        case TCS_BOOL: return CAST_BOOL;
        case TCS_STRING: return CAST_STR;
        case TCS_ARRAY: return CAST_ARRAY;
        case TCS_STRUCT: return CAST_STRUCT;
        case TCS_TUPLE: return CAST_TUPLE;
        case TCS_FUNCTION: return CAST_FN;
        case TCS_JOIN: return CAST_OBJ;
        case TCS_NOMINAL: break;
        default: return CAST_OTHER;
    }
    if (sem_is_value_struct(s)) return CAST_STRUCT;
    if (sem_is_object_nominal(s)) return CAST_OBJ;
    const tc_decl *d = (const tc_decl *)s->decl;
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return CAST_OTHER;
    return d->aliased->kind == TC_T_ENUM ? CAST_ENUM : d->aliased->kind == TC_T_STRENUM ? CAST_STR :
           d->aliased->kind == TC_T_OPAQUE ? CAST_OPAQUE : CAST_OTHER;
}

static int cast_fits(tc_check *cc, tc_sem *from, tc_sem *to) {
    return prove_checked_type_readonly(cc, tc_sem_unqual(cc->sem, from), tc_sem_unqual(cc->sem, to), TC_REL_CONVERSION_FREE) != 0;
}

/* Spec 2.9.18.1: `as` never tests anything when the program runs. */
static int check_plain_cast(tc_check *cc, tc_expr *e, tc_sem *src, tc_sem *r, tc_sem *sb, tc_sem *tb) {
    cast_family from = cast_family_of(sb), to = cast_family_of(tb);
    int scalar = from == CAST_NUM || from == CAST_ENUM || from == CAST_BOOL;
    if (src->kind == TCS_NULLABLE && r->kind != TCS_NULLABLE && r->kind != TCS_ANY)
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "a nullable value does not convert to a type that is not nullable: unwrap it first");
    else if (src->kind == TCS_NULLABLE && scalar && tb != sb)
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "a conversion takes a value that is not nullable: unwrap it first");
    else if (to == CAST_ENUM && sb != tb && (from == CAST_NUM || from == CAST_ENUM || from == CAST_BOOL))
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "a value does not convert to an enum with 'as' (use 'as?')");
    else if ((from == CAST_BOOL) != (to == CAST_BOOL) && (scalar || to == CAST_NUM))
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "'bool' and the numbers do not convert into each other");
    else if ((from == CAST_OBJ || from == CAST_ARRAY || from == CAST_STRUCT) && to == from && !tb->ctor &&
             !(e->a && (e->a->kind == TC_E_ARRAY || e->a->kind == TC_E_STRUCT)) && !cast_fits(cc, sb, tb))
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "this cast can fail or relates unrelated types (use 'as?' for a cast that can fail)");
    else if (from == CAST_STR && to == CAST_STR && !cast_fits(cc, sb, tb) && !strenum_names_literal(tb, e->a))
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "this cast can fail (use 'as?')");
    else if (from == CAST_OPAQUE && to == CAST_OPAQUE && !cast_fits(cc, sb, tb))
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "a cast between unrelated types");
    else if (from != to && from != CAST_OTHER && to != CAST_OTHER && !(from == CAST_ENUM && to == CAST_NUM) && !cast_fits(cc, sb, tb))
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "a cast between unrelated types");
    else return 0;
    return 1;
}

/* Spec 2.9.18.2: an `as?` is impossible, decided by the operand's type, or tested when it runs. */
static void check_tested_cast(tc_check *cc, tc_expr *e, tc_sem *src, tc_sem *sb, tc_sem *tb) {
    if (src->kind == TCS_NULL) {
        diag(cc, e, TC_RULE_CAST_DECIDED, "'as?' is always null: the operand is null");
        return;
    }
    if (tb->kind == TCS_NULL) {
        if (coalesce_nonnull(src)) diag(cc, e, TC_RULE_CAST_DECIDED, "'as?' is always null: the operand's type decides it");
        return;
    }
    cast_family from = cast_family_of(sb), to = cast_family_of(tb);
    if (from == CAST_OTHER || to == CAST_OTHER || (from == CAST_NUM && to == CAST_ENUM)) return;
    if ((from == CAST_OPAQUE || to == CAST_OPAQUE) && sb != tb) {
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "an opaque handle does not convert: 'as?' can neither expose a handle nor make one");
        return;
    }
    int shape = from == CAST_ARRAY || from == CAST_STRUCT || from == CAST_TUPLE;
    if (from != to || (from == CAST_NUM && sb != tb) || (shape && !cast_fits(cc, sb, tb))) {
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "'as?' relates types that can never be related");
        return;
    }
    is_answer ans = is_answer_of(cc, src, tb);
    if (ans == IS_NEVER && cast_fits(cc, sb, tb)) ans = src->kind == TCS_NULLABLE ? IS_UNLESS_NULL : IS_ALWAYS;
    if (ans == IS_ALWAYS || ans == IS_NEVER)
        diag(cc, e, TC_RULE_CAST_DECIDED, "'as?' is always %s: the operand's type decides it", ans == IS_ALWAYS ? "successful (write 'as')" : "null");
}

static tc_sem *type_of_cast(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *src = e->a ? type_of(cc, e->a) : P(cc, TCS_ANY);
    if (void_not_a_value(cc, e->a, src, "it cannot be cast") ||
        tuple_not_destructured(cc, e->a, src)) return P(cc, TCS_ERROR);
    r = tc_lower_type_scoped(cc->sem, cc->scope, e->type);
    if (!(r->kind == TCS_NOMINAL && r->ctor)) {        /* a written type passes every annotation check; a constructor takes its variant's arguments below */
        int before = cc->errors;
        check_type_ann(cc, e->type);
        if (cc->errors != before) return e->cast_op == TC_CAST_AS_QUESTION ? tc_sem_nullable(cc->sem, r) : r;
    }
    if (untyped_empty(e->a) && !is_empty_array_literal(e->a) && untyped_empty_use(cc, e->a))
        return e->cast_op == TC_CAST_AS_QUESTION ? tc_sem_nullable(cc->sem, r) : r;
    if (e->cast_op == TC_CAST_AS_QUESTION && type_mentions_const(e->type))
        diag(cc, e, TC_RULE_TYPE_CONST_IN_TEST, "'as?' tests the run-time type: write it without 'const'; the value's restriction is kept");
    {   /* `r1 as! Result.Ok` names the constructor but no generic arguments — take them
         * from the value being cast, exactly as `is`-narrowing does. Without this the
         * result is an argless `Result.Ok` whose payload reads back as the
         * uninstantiated `T`, so `(r1 as! Result.Ok).value` had no usable type. */
        tc_sem *sb = src->kind == TCS_NULLABLE ? src->elem : src;
        if (r->kind == TCS_NOMINAL && r->ctor && r->nmembers == 0 &&
            sb->kind == TCS_NOMINAL && sb->decl == r->decl && sb->nmembers > 0)
            r = tc_sem_vctor(cc->sem, r->decl, r->name, r->namelen,
                             sb->members, sb->nmembers, r->ctor, r->ctorlen);
    }
    int callable_fit = callable_cast_fit(cc, e, src, r);
    int tested_instance = cc->concrete_instance && e->cast_op == TC_CAST_AS_QUESTION;
    if (callable_fit < 0 && !tested_instance) {
        tc_sem *sb = src->kind == TCS_NULLABLE ? src->elem : src;
        if (r->kind == TCS_NOMINAL && r->ctor && sb->kind == TCS_NOMINAL && sb->decl != r->decl &&
            e->cast_op == TC_CAST_AS_QUESTION &&
            !variant_ctor_compatible(cc, (tc_decl *)sb->decl, (tc_decl *)r->decl, r->ctor, r->ctorlen))
            diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "impossible cast: '%.*s.%.*s' names a constructor of another variant than the value's", r->namelen, r->name, r->ctorlen, r->ctor);
    }
    if (e->cast_op == TC_CAST_AS && src->kind == TCS_NULL &&   /* `null as T` needs a nullable T */
        r->kind != TCS_NULLABLE && r->kind != TCS_ANY && r->kind != TCS_NULL)
        diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "invalid cast: 'null' requires a nullable target type");
    if (e->cast_op == TC_CAST_AS && callable_fit != 0 && src->kind != TCS_NULL) {
        tc_sem *sb = src->kind == TCS_NULLABLE ? src->elem : src;
        tc_sem *target = r->kind == TCS_NULLABLE ? r->elem : r;
        tc_decl *rd = target->kind == TCS_NOMINAL ? (tc_decl *)target->decl : NULL;
        if (target->ctor && rd && rd->kind == TC_D_TYPE && rd->aliased && rd->aliased->kind == TC_T_VARIANT &&
            (callable_fit < 0 || sb->kind != TCS_NOMINAL || !sb->ctor))
            diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "cannot safely cast to a variant constructor with plain 'as' (use 'as?')");
    }
    {
        tc_sem *sb2 = src->kind == TCS_NULLABLE ? src->elem : src;
        tc_sem *tb2 = r->kind == TCS_NULLABLE ? r->elem : r;
        if (callable_fit == 0 && !tested_instance) {
            diag(cc, e, TC_RULE_CAST_IMPOSSIBLE,
                 "cast cannot preserve the stored type or function contract");
        }
        if (callable_fit < 0 && e->cast_op == TC_CAST_AS && e->a && /* Other literal casts retain contextual validation. */
            (e->a->kind == TC_E_STRUCT ||
             (e->a->kind == TC_E_ARRAY && tb2->kind == TCS_ARRAY))) {
            if (e->a->kind == TC_E_STRUCT) {
                if (!assignable_ctx(cc, e->a, src, tb2))
                    diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "cast target does not match the struct literal");
            } else for (int li = 0; li < e->a->nlist; li++) {
                tc_expr *el = e->a->list[li];
                if (!el || el->kind != TC_E_STRUCT) continue;
                if (!assignable_ctx(cc, el, type_of(cc, el), tb2->elem)) {
                    diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "cast target does not match an array element literal");
                    break;
                }
            }
        }
        tc_sym *subject = e->a && e->a->kind == TC_E_IDENT && cc->scope ? tc_scope_lookup(cc->scope, e->a->name, e->a->namelen) : NULL;
        int generic = tc_sem_contains_named(src) || tc_sem_contains_named(r) ||
                      (subject && subject->type && tc_sem_contains_named((tc_sem *)subject->type));
        if ((generic || cc->concrete_instance) && e->cast_op == TC_CAST_AS_QUESTION) goto cast_result;
        int said = !generic && e->cast_op == TC_CAST_AS && callable_fit != 0 && check_plain_cast(cc, e, src, r, sb2, tb2);
        if (!generic && e->cast_op == TC_CAST_AS_QUESTION && !(callable_fit == 0 && !tested_instance)) check_tested_cast(cc, e, src, sb2, tb2);
        if (said) { }
        else if (e->cast_op == TC_CAST_AS && ((sem_is_object_nominal(sb2) && tb2->kind == TCS_ARRAY) ||   /* class ↔ array: never castable */
             (sb2->kind == TCS_ARRAY && sem_is_object_nominal(tb2))) && src->kind != TCS_NULL)
            diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "cannot cast between an object type and an array");
        else if (e->cast_op == TC_CAST_AS && ((is_num(sb2->kind) && sem_is_object_nominal(tb2)) ||        /* number ↔ class/interface/variant */
            (sem_is_object_nominal(sb2) && is_num(tb2->kind))))
            diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "cannot cast between a numeric value and an object type");
        else if (!unknown_operand(sb2->kind) && !unknown_operand(tb2->kind) &&
            sb2->kind != TCS_NULL && src->kind != TCS_NULLABLE) {   /* `x as! T` on a T? is a checked denull */
            int s_num = is_num(sb2->kind), t_num = is_num(tb2->kind);
            int s_ptrish = sb2->kind == TCS_NOMINAL || sb2->kind == TCS_STRUCT || sb2->kind == TCS_ARRAY || sb2->kind == TCS_STRING;
            int t_ptrish = tb2->kind == TCS_NOMINAL || tb2->kind == TCS_STRUCT || tb2->kind == TCS_ARRAY || tb2->kind == TCS_STRING;
            if (e->cast_op != TC_CAST_AS) { /* decided above */ }
            else if ((s_num && t_ptrish && tb2->kind != TCS_STRING) || (s_ptrish && t_num && sb2->kind != TCS_NOMINAL))
                diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "cannot cast between a numeric value and an object type");   /* 42 as Point */
            else if (sb2->kind == TCS_ARRAY && tb2->kind == TCS_ARRAY &&
                     is_num(sb2->elem->kind) && is_num(tb2->elem->kind) && sb2->elem->kind != tb2->elem->kind)
                diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "a cast does not convert array elements (depth-0) — map explicitly");   /* byte[] as int[] */
            else if (sb2->kind == TCS_ARRAY && tb2->kind == TCS_ARRAY &&
                     (is_num(sb2->elem->kind) != is_num(tb2->elem->kind)) &&
                     !unknown_operand(sb2->elem->kind) && !unknown_operand(tb2->elem->kind) &&
                     sb2->elem->kind != TCS_NEVER)
                diag(cc, e, TC_RULE_CAST_IMPOSSIBLE, "cannot cast between arrays of unrelated element types");   /* byte[] as string[] */
        }
    }
cast_result:
    r = read_through(cc, src, r);
    if (e->cast_op == TC_CAST_AS_QUESTION) r = tc_sem_nullable(cc->sem, r);
    return r;
}

/* `TC_E_IS`: `x is T`: T must be runtime-tagged */
static tc_sem *type_of_is(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *src = e->a ? type_of(cc, e->a) : NULL;
    if (tuple_not_destructured(cc, e->a, src)) return P(cc, TCS_BOOL);
    if (void_not_a_value(cc, e->a, src, "it cannot be tested")) return P(cc, TCS_BOOL);
    if (type_mentions_const(e->type))
        diag(cc, e, TC_RULE_TYPE_CONST_IN_TEST, "'is' tests the run-time type: write it without 'const'; the value's restriction is kept");
    if (e->type) {
        tc_sem *rt = tc_lower_type_scoped(cc->sem, cc->scope, e->type);
        tc_sem *base = rt->kind == TCS_NULLABLE ? rt->elem : rt;
        if (!(base->kind == TCS_NOMINAL && base->ctor)) {   /* a written type passes every annotation check; a constructor is judged below */
            int before = cc->errors;
            check_type_ann(cc, e->type);
            if (cc->errors != before) return P(cc, TCS_BOOL);
        }
        if (rt->kind == TCS_NULL && e->a && src && !cc->concrete_instance && coalesce_nonnull(src) && !tc_sem_contains_named(src))
            diag(cc, e, TC_RULE_IS_DECIDED, "'is null' on a value that is never null here");
        int before = cc->errors, warned = cc->warnings;
        if (base->kind == TCS_NOMINAL && e->type->kind == TC_T_NAME) {
            tc_decl *bd = (tc_decl *)base->decl;
            if (bd && bd->kind == TC_D_TYPE && bd->aliased && bd->aliased->kind == TC_T_VARIANT) {
                int dotted = 0;                  /* `is Variant.Ctor` ok; `is Variant` / `…<T>` not */
                for (int i = 0; i < e->type->namelen; i++) if (e->type->name[i] == '.') { dotted = 1; break; }
                if (!dotted && e->type->ngargs == 0)   /* `is Variant<args>` / `is Variant.Ctor` are valid */
                    diag(cc, e, TC_RULE_IS_DECIDED, "invalid 'is' check: a bare variant needs a constructor (e.g. 'V.Ctor')");
                else if (dotted && src) {         /* `x is Other.Ctor`: the constructor must be the subject's variant's */
                    tc_sem *sb = src->kind == TCS_NULLABLE ? src->elem : src;
                    tc_decl *sd = sb && sb->kind == TCS_NOMINAL ? (tc_decl *)sb->decl : NULL;
                    if (sd && sd != bd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_VARIANT) {
                        const char *cn = e->type->name + e->type->namelen; int cl = 0;
                        while (cn > e->type->name && cn[-1] != '.') { cn--; cl++; }
                        if (!variant_ctor_compatible(cc, sd, bd, cn, cl))
                            diag(cc, e, TC_RULE_IS_DECIDED, "invalid 'is' check: '%.*s' names a constructor of another variant than the value's", e->type->namelen, e->type->name);
                    }
                }
                if (dotted && e->type->ngargs > 0 && src) {   /* `x is V.Ctor<U>` where x's V args ≠ U → TCW09806 */
                    tc_sem *sb = src->kind == TCS_NULLABLE ? src->elem : src;
                    if (sb && sb->kind == TCS_NOMINAL && sb->decl == base->decl)
                        for (int i = 0; i < sb->nmembers && i < base->nmembers; i++)
                            if (sb->members[i] != base->members[i] &&
                                !unknown_operand(sb->members[i]->kind) && !unknown_operand(base->members[i]->kind)) {
                                diag(cc, e, TC_RULE_IS_DECIDED, "incompatible generic arguments in 'is' check");
                                break;
                            }
                }
            }
        }
        is_answer ans = is_answer_of(cc, src, rt);
        tc_sym *subject = e->a && e->a->kind == TC_E_IDENT && cc->scope ? tc_scope_lookup(cc->scope, e->a->name, e->a->namelen) : NULL;
        int generic = subject && subject->type && tc_sem_contains_named((tc_sem *)subject->type);
        if (cc->errors == before && cc->warnings == warned && !cc->concrete_instance && !generic && (ans == IS_ALWAYS || ans == IS_NEVER))
            diag(cc, e, TC_RULE_IS_DECIDED, "'is' test is always %s: the operand's type decides it", ans == IS_ALWAYS ? "true" : "false");
    }
    r = P(cc, TCS_BOOL); return r;
    return r;
}

/* `TC_E_TUPLE` */
static tc_sem *type_of_tuple(tc_check *cc, tc_expr *e) {
    tc_sem *m[256]; int n = e->nlist > 256 ? 256 : e->nlist;
    const void *outer = cc->await_all_tuple;
    if (cc->await_all_seen) await_all_tuple(cc, e);
    for (int i = 0; i < n; i++) {
        m[i] = type_of(cc, e->list[i]);
        if (m[i]->kind == TCS_TUPLE) { diag(cc, e->list[i], TC_RULE_TUPLE_NESTED, "a tuple's elements are never tuples"); m[i] = P(cc, TCS_ERROR); }
        if (void_not_a_value(cc, e->list[i], m[i], "it cannot be a tuple element")) m[i] = P(cc, TCS_ERROR);
    }
    cc->await_all_tuple = outer;
    return tc_sem_tuple(cc->sem, m, n);
}

static int spread_may_be_struct(tc_check *cc, tc_sem *t) {
    if (t->kind == TCS_ANY || t->kind == TCS_ERROR) return 1;
    if (t->kind != TCS_NAMED) return 0;
    tc_sem *bound = generic_constraint(cc, t);
    return !bound || bound->kind == TCS_ANY || bound->kind == TCS_ERROR || sem_is_value_struct(bound);
}

/* `TC_E_STRUCT`: `{x: a, y: b, ...spread}` → merged struct */
static tc_sem *type_of_struct(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    int fc = 0, ok = 1, n = e->nlist;
    tc_expr *over = NULL;
    if (n == 0) { diag(cc, e, TC_RULE_LITERAL_EMPTY_STRUCT, "'{}' is not a struct literal"); return r; }
    if (e->fnames) for (int i = 0; i < n; i++)   /* TCE10011: a field name given twice explicitly */
        if (e->fnames[i])
            for (int j = 0; j < i; j++)
                if (e->fnames[j] && name_eq(e->fnames[j], e->fnamelens[j], e->fnames[i], e->fnamelens[i]))
                    { diag(cc, e->list[i], TC_RULE_LITERAL_DUPLICATE_FIELD, "duplicate field '%.*s'", e->fnamelens[i], e->fnames[i]); break; }
    for (int i = 0; i < n; i++)                  /* TCE10010: fields are never filled by position */
        if (!(e->fnames && e->fnames[i]) && !(e->fspread && e->fspread[i])) {
            diag(cc, e->list[i], TC_RULE_LITERAL_UNNAMED_FIELD,
                 "a struct literal item is 'name: value' or a bare name: fields are never filled by position");
            for (int j = 0; j < n; j++) type_of(cc, e->list[j]);
            return r;
        }
    const char **fn = malloc(sizeof(*fn) * TC_MAX_STRUCT_FIELDS); int *fl = malloc(sizeof(*fl) * TC_MAX_STRUCT_FIELDS);
    tc_sem **ty = malloc(sizeof(*ty) * TC_MAX_STRUCT_FIELDS);
    unsigned char *copied = calloc(TC_MAX_STRUCT_FIELDS, 1);   /* the field's type came from a spread */
    if (!fn || !fl || !ty || !copied) abort();
    for (int i = 0; i < n; i++) {
        tc_expr *el = e->list[i];
        tc_sem *vt = type_of(cc, el);
        if (vt->kind == TCS_TUPLE && e->fnames && e->fnames[i])   /* TCE05018: no tuple-typed fields */
            diag(cc, el, tuple_value_rule(el), el->kind == TC_E_TUPLE ? "a tuple value cannot initialize a struct field"
                                                                    : "a tuple cannot initialize a struct field - destructure it first");
        if (!cc->concrete_instance) void_not_a_value(cc, el, vt, "it cannot initialize a struct field");
        if (e->fnames && e->fnames[i]) {        /* explicit `name: val` (overrides a spread field) */
            int at = -1;
            for (int j = 0; j < fc; j++) if (fl[j] == e->fnamelens[i] && memcmp(fn[j], e->fnames[i], (size_t)fl[j]) == 0) { at = j; break; }
            if (at >= 0) { if (!copied[at]) ty[at] = vt; }   /* a field a spread copied keeps its type (spec 2.9.11) */
            else if (fc < TC_MAX_STRUCT_FIELDS) { fn[fc] = e->fnames[i]; fl[fc] = e->fnamelens[i]; ty[fc] = vt; fc++; }
            else if (!over) over = el;
        } else if (e->fspread && e->fspread[i] && sem_is_value_struct(vt) && vt->kind != TCS_NULLABLE && vt->kind != TCS_TUPLE) {   /* `...struct` spread (source kept bare) */
            tc_sem *src = vt->kind == TCS_STRUCT ? vt : tc_lower_struct_instance(cc->sem, vt);
            for (int j = 0; src && j < src->nmembers; j++) {
                int at = -1;
                for (int k = 0; k < fc; k++) if (fl[k] == src->fnamelens[j] && memcmp(fn[k], src->fnames[j], (size_t)fl[k]) == 0) { at = k; break; }
                tc_sem *field = read_through(cc, vt, src->members[j]);
                if (at >= 0) { ty[at] = field; copied[at] = 1; }
                else if (fc < TC_MAX_STRUCT_FIELDS) { fn[fc] = src->fnames[j]; fl[fc] = src->fnamelens[j]; ty[fc] = field; copied[fc] = 1; fc++; }
                else if (!over) over = el;
            }
            if (!src) ok = 0;
        } else {                                /* a spread of no struct type */
            ok = 0;
            if (e->fspread && e->fspread[i] && !spread_may_be_struct(cc, vt))
                diag(cc, el, TC_RULE_LITERAL_BAD_SPREAD, "only a struct can be spread into a struct literal");
        }
    }
    if (e->fspread && e->fnames)
        for (int i = 0; i < n; i++)
            if (spread_override_fault(cc, e, i))
                diag(cc, e->list[i], TC_RULE_LITERAL_SPREAD_OVERRIDE_TYPE, "spread override field type does not match the source");
    if (over) {
        diag(cc, over, TC_RULE_STRUCT_FIELD_LIMIT, "this struct literal has more than %d fields: a struct holds at most %d", TC_MAX_STRUCT_FIELDS, TC_MAX_STRUCT_FIELDS);
        ok = 0;
    }
    r = ok ? tc_sem_struct(cc->sem, fn, fl, ty, fc) : P(cc, TCS_ANY);
    free(fn); free(fl); free(ty); free(copied);
    return r;
}

/* `[1, 2]`, `[[1], [2.5]]`: nothing but bare numeric literals inside, at any depth */
static int array_of_num_literals(tc_expr *x) {
    if (!x || x->kind != TC_E_ARRAY || x->nlist == 0) return 0;
    for (int i = 0; i < x->nlist; i++) {
        tc_expr *el = x->list[i];
        if (is_int_literal(el) || is_float_literal(el)) continue;
        if (!array_of_num_literals(el)) return 0;
    }
    return 1;
}
static int array_has_float_literal(tc_expr *x) {
    for (int i = 0; i < x->nlist; i++) {
        tc_expr *el = x->list[i];
        if (is_float_literal(el)) return 1;
        if (el->kind == TC_E_ARRAY && array_has_float_literal(el)) return 1;
    }
    return 0;
}
/* `TC_E_ARRAY` */
static tc_sem *type_of_array(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *want = (tc_sem *)cc->join_expected; cc->join_expected = NULL;   /* the target array type, when there is one */
    if (want && want->kind != TCS_ARRAY) want = NULL;
    if (e->nlist == 0) { r = tc_sem_array(cc->sem, P(cc, TCS_NEVER)); return r; }
    /* LUB of the non-literal, non-deferred elements; int literals adapt to it.
     * `null` elements are collected separately (`T` + `null` → `T?`), so a mix like
     * `[null, 5]` yields `int?[]` rather than failing to unify null with int. */
    tc_sem *base = NULL; int has_unknown = 0, has_null = 0, base_nums = 0, base_lit = 0, all_fit = 1, nempty = 0;
    tc_sem *elem_ctx = want && !tc_sem_contains_named(want->elem) ? want->elem : NULL;   /* each element is typed against the target's element type */
    const void *own_expect_node = cc->expect_node; void *own_expect_type = cc->expect_type;
    for (int i = 0; i < e->nlist; i++) {
        tc_expr *el = e->list[i];
        if (elem_ctx && !(el->kind == TC_E_UNARY && el->op == TC_TOK_ELLIPSIS)) {
            cc->expect_node = el; cc->expect_type = elem_ctx;
            if (joins_branches(el)) cc->join_expected = elem_ctx;
            if (el->kind == TC_E_LAMBDA && elem_ctx->kind == TCS_FUNCTION) cc->lam_expected = elem_ctx;
        }
        tc_sem *t = type_of(cc, el);
        if (elem_ctx) { cc->lam_expected = NULL; cc->join_expected = NULL; cc->expect_node = own_expect_node; cc->expect_type = own_expect_type; }
        if (untyped_empty(el)) { nempty++; continue; }         /* `[]` takes the other elements' type */
        if (!cc->concrete_instance && void_not_a_value(cc, el, t, "it cannot be an array element")) { has_unknown = 1; continue; }
        if (t->kind == TCS_TUPLE)             /* TCE05020: a tuple has no value representation */
            diag(cc, el, tuple_value_rule(el), el->kind == TC_E_TUPLE ? "a tuple value cannot be an array element"
                                                                    : "a tuple cannot be an array element - destructure it first");
        if (el->kind == TC_E_UNARY && el->op == TC_TOK_ELLIPSIS) {
            if (t->kind == TCS_ARRAY) t = read_through(cc, t, t->elem);   /* `...arr` contributes the element type */
            else if (!unknown_operand(t->kind)) diag(cc, el, TC_RULE_LITERAL_BAD_SPREAD, "spread '...' requires an array");
        }
        if (want) all_fit = all_fit && (names_scope_param(cc, want->elem, 0) ? strict_generic_ret(cc, el, t, want->elem)   /* a `T[]` target takes T elements only */
                                                                     : assignable_ctx(cc, el, t, want->elem));
        if (t->kind == TCS_NULL) { has_null = 1; continue; }
        if (t->kind == TCS_ANY || t->kind == TCS_ERROR) { has_unknown = 1; continue; }   /* a type parameter element joins like any other: `[x, y]` with `x: T`, `y: U` has no element type */
        if (is_int_literal(el) || is_float_literal(el)) continue;
        if (!base) { base = t; base_nums = array_of_num_literals(el); base_lit = el->kind == TC_E_ARRAY || el->kind == TC_E_STRUCT; continue; }
        tc_sem *cm = join_types(cc, base, t);         /* nominals LUB by decl+args (`Result.Ok`+`Result.Err` → `Result<…>`); a type
                                                       * parameter joins with itself, its nullable or its bound only */
        if (cm->kind == TCS_ERROR && base_nums && array_of_num_literals(el)) {
            if (array_has_float_literal(el)) base = t;   /* nested literals: `[[1, 2], [2.5]]` is f64[][] */
        }
        else if (cm->kind == TCS_ERROR && join_nominals(cc, base, t))
            base = join_nominals(cc, base, t);           /* two classes: their common interface */
        else if (cm->kind == TCS_ERROR && want && all_fit)
            { base = want->elem; has_unknown = 1; }      /* a target checks each element instead of a common type */
        else if (cm->kind == TCS_ERROR && base_lit && (el->kind == TC_E_ARRAY || el->kind == TC_E_STRUCT))
            { TC_LENIENT("nested literals are typed by the target, if any"); has_unknown = 1; }   /* `[[a, b?], [c, d]]` into `T?[][]` */
        else { base = cm; base_nums = base_nums && array_of_num_literals(el); base_lit = base_lit && (el->kind == TC_E_ARRAY || el->kind == TC_E_STRUCT); }
    }
    int typed = base != NULL;                    /* some element has a type of its own */
    if (!base) {                                  /* only literals / nulls / deferred: a float literal wins (`[1, 2.5]` is f64[]) */
        for (int i = 0; i < e->nlist; i++) {
            tc_sem *t = type_of(cc, e->list[i]);
            if (e->list[i]->kind == TC_E_UNARY && e->list[i]->op == TC_TOK_ELLIPSIS && t->kind == TCS_ARRAY) t = read_through(cc, t, t->elem);   /* `...xs` with `xs: T[]` contributes a `T` */
            if (t->kind == TCS_NULL) continue;
            if (untyped_empty(e->list[i])) {      /* among untyped empty arrays: the one the others fit */
                if (!typed && (!base || !assignable_ctx(cc, e->list[i], t, base))) base = t;
                continue;
            }
            if (!typed || (is_float_literal(e->list[i]) && is_int(base->kind))) { base = t; typed = 1; }
        }
        if (!base) base = P(cc, TCS_NULL);       /* all null → ambiguous element type */
    }
    int bad = base->kind == TCS_ERROR;
    if (!bad && nempty && !has_unknown)          /* spec 3.4.4: each untyped empty array is one of the element type */
        for (int i = 0; i < e->nlist && !bad; i++)
            if (untyped_empty(e->list[i]) && !assignable_ctx(cc, e->list[i], type_of(cc, e->list[i]), base)) bad = 1;
    if (!bad && nempty && !typed && !has_unknown)
        for (int i = 0; i < e->nlist && !e->empty_lit; i++) e->empty_lit = untyped_empty(e->list[i]);
    if (!bad && !has_unknown)                    /* literals must still adapt to base; a type parameter adapts no literal */
        for (int i = 0; i < e->nlist; i++)
            if ((is_int_literal(e->list[i]) || is_float_literal(e->list[i])) &&
                (names_scope_param(cc, base, 0) || !assignable_ctx(cc, e->list[i], type_of(cc, e->list[i]), base))) { bad = 1; break; }
    if (has_null && !bad && !has_unknown && base->kind != TCS_NULL)
        base = tc_sem_nullable(cc->sem, base);   /* `T` + `null` → `T?` */
    if (bad && !has_unknown) {
        if (e->rest_comp) diag(cc, e, TC_RULE_TYPE_MISMATCH, "the arguments of rest component %d do not share one type", e->rest_comp);
        else diag(cc, e, TC_RULE_LITERAL_NO_COMMON_ELEMENT_TYPE, "cannot infer common type for array elements");
    }
    r = tc_sem_array(cc->sem, (bad && !has_unknown) ? P(cc, TCS_ERROR) : base);
    return r;
}

/* `TC_E_INDEX` */
/* `t` with the method's own type parameters replaced by the type arguments stamped on `e`. */
static tc_sem *stamped_subst(tc_check *cc, tc_expr *e, const tc_method *me, tc_sem *t) {
    tc_gbind b[16]; int nb = 0;
    for (int g = 0; g < me->ngenerics && g < e->ntargs && nb < 16; g++)
        if (e->targs[g]) { b[nb].name = me->generics[g].name; b[nb].len = me->generics[g].namelen; b[nb].type = (tc_sem *)e->targs[g]; nb++; }
    return nb ? tc_subst(cc->sem, t, b, nb) : t;
}

/* Spec 2.9.14.1: `a[-x + 1]` reads as a reverse index whose whole index is a binary expression
 * that starts with the reverse minus; the distance is written in parentheses, `a[-(x + 1)]`. */
static int ambiguous_reverse_index(const tc_expr *ix) {
    if (!ix || ix->kind != TC_E_BINARY || ix->paren) return 0;
    const tc_expr *x = ix;
    while (x && x->kind == TC_E_BINARY && !x->paren) x = x->a;
    return x && x->kind == TC_E_UNARY && x->op == TC_TOK_MINUS && !x->paren;
}

/* A built-in index or reverse distance is a `uint`; a bare literal takes that type here. */
static void check_index_uint(tc_check *cc, tc_expr *ix, tc_sem *it, const char *what) {
    if (!it || it->kind == TCS_ANY || it->kind == TCS_ERROR || it->kind == TCS_NAMED || it->kind == TCS_NEVER) return;
    if (assignable_ctx(cc, ix, it, P(cc, TCS_UINT))) return;
    char tn[128]; tc_sem_to_string(it, tn, sizeof tn);
    diag(cc, ix, TC_RULE_INDEX_NOT_UINT, "%s is a 'uint', not '%s': convert it with 'as uint'", what, tn);
}

static int is_open_index_base(const tc_sem *b) {
    return b->kind == TCS_ANY || b->kind == TCS_ERROR || b->kind == TCS_NAMED || b->kind == TCS_NEVER;
}

static tc_sem *type_of_index(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *base = type_of(cc, e->a);
    untyped_empty_use(cc, e->a);
    int ambiguous[8] = {0};
    for (int i = 0; i < e->nlist && i < 8; i++)
        if ((ambiguous[i] = ambiguous_reverse_index(e->list[i])) != 0) {
            diag(cc, e->list[i], TC_RULE_INDEX_AMBIGUOUS_REVERSE, "a reverse index with a binary operator at its top level is ambiguous: write the distance in parentheses, 'a[-(x + 1)]'");
            tc_expr *x = e->list[i];                   /* the operands are typed; the minus is neither a negation nor a distance */
            for (; x->kind == TC_E_BINARY; x = x->a) { type_of(cc, x->b); x->sem = r; }
            type_of(cc, x->a);
            x->sem = r;
        }
    for (int i = 0; i < e->nlist && i < 8; i++) if (ambiguous[i]) return r;   /* the index has no meaning: nothing more is judged */
    if (tuple_not_destructured(cc, e->a, base)) return r;
    if (void_not_a_value(cc, e->a, base, "it cannot be indexed")) {
        for (int i = 0; i < e->nlist; i++) if (e->list[i]) type_of(cc, e->list[i]);
        return r;
    }
    tc_sem *ib = base->kind == TCS_NULLABLE ? base->elem : base;
    {   /* the operator's parameters are the context of its indices, and of the stored value */
        int wr = cc->assign_index == (const void *)e && cc->assign_value != NULL;
        tc_expr *xa[9]; int xn = e->nlist > 8 ? 8 : e->nlist;
        for (int i = 0; i < xn; i++) xa[i] = e->list[i];
        if (wr) xa[xn++] = (tc_expr *)cc->assign_value;
        fn_args_context(cc, e, ib, wr ? "[]=" : "[]", wr ? 3 : 2, xa, xn);
    }
    if (!e->rest_done && (ib->kind == TCS_NOMINAL || (ib->kind == TCS_STRUCT && ib->name && ib->namelen))) {   /* an `[]` / `[]=` with a rest group regroups the indices */
        int wr = cc->assign_index == (const void *)e && cc->assign_value != NULL;
        const char *op = wr ? "[]=" : "[]"; int ol = wr ? 3 : 2;
        tc_method *me = ib->kind == TCS_NOMINAL ? resolve_recv_method(ib, op, ol) : proto_method_decl(cc, ib, op, ol, -1);
        if (me && !me->rest_bad) rest_rewrite_call(cc, e, me->params, me->nparams, wr ? 1 : 0, op, ol);
    }
    tc_sem *unbound = NULL;                      /* a type parameter whose bound defines no `[]` */
    int nullable_param = 0;                      /* `x: T?` whose bound defines `[]`: not indexed without `!` */
    int chain_null = base->kind == TCS_NULLABLE && in_optional_chain(e->a);   /* `c?.x[i]`: indexed as `x`, the result nullable */
    if (ib->kind == TCS_NAMED && scope_param_in(cc, ib, 0) && union_bound_operator(cc, NULL, ib, "[]", 2, NULL, NULL, 0, 0)) {
        /* `x[i]` with `x: T`, `T: A | B` of classes or interfaces: every alternative's `[]`, `[-]`, `[]=` or `[-]=` */
        int rev = e->nlist == 1 && e->list[0] && e->list[0]->kind == TC_E_UNARY && e->list[0]->op == TC_TOK_MINUS;
        int wr = cc->assign_index == (const void *)e && cc->assign_value != NULL;
        if (rev && wr && !union_bound_operator(cc, NULL, ib, "[-]=", 4, NULL, NULL, 0, 1)) rev = 0;   /* no `[-]=`: `[]=` takes the index as written */
        const char *op = wr ? (rev ? "[-]=" : "[]=") : (rev ? "[-]" : "[]");
        tc_expr *xa[9]; tc_sem *xt[9]; int xn = e->nlist > 8 ? 8 : e->nlist;
        for (int i = 0; i < xn; i++) { xa[i] = rev ? e->list[i]->a : e->list[i]; xt[i] = type_of(cc, xa[i]); }
        if (wr) { xa[xn] = (tc_expr *)cc->assign_value; xt[xn] = type_of(cc, xa[xn]); xn++; }
        tc_sem *us = union_bound_operator(cc, e, ib, op, (int)strlen(op), xa, xt, xn, 0);
        if (us->kind != TCS_FUNCTION) return P(cc, TCS_ANY);
        if (base->kind == TCS_NULLABLE && !chain_null)
            diag(cc, e, TC_RULE_CALL_NULLABLE_CALLEE, "a nullable value is not indexed with '[]': test it for null or use '!' first");
        if (wr) { cc->assign_setter = 1; return us->members[us->nmembers - 1]; }
        return chain_null && us->elem->kind != TCS_ANY && us->elem->kind != TCS_ERROR && us->elem->kind != TCS_NULLABLE
               ? tc_sem_nullable(cc->sem, us->elem) : us->elem;
    }
    if (ib->kind == TCS_NAMED && scope_param_in(cc, ib, 0)) {   /* `x[i]` with `x: T`: through T's bound, like a method call */
        const char *op = cc->assign_index == (const void *)e ? "[]=" : "[]";
        tc_sem *rb = call_receiver(cc, ib, op, (int)strlen(op));   /* a join offers every member's overloads */
        tc_sem *m = rb != ib && (rb->kind == TCS_NOMINAL || rb->kind == TCS_JOIN) ? member_type(cc, NULL, rb, op, (int)strlen(op)) : NULL;
        if (m && m->kind == TCS_FUNCTION) { nullable_param = base->kind == TCS_NULLABLE && !in_optional_chain(e->a); ib = base = rb; }
        else unbound = ib;
    }
    /* a class with a `fn [-](…)` reverse-index operator: `r[-1u]` applies it (the minus is
     * operator syntax there too — layered clo_reverse_index_last, cloex_index_negative) */
    int obj = ib->kind == TCS_NOMINAL || ib->kind == TCS_JOIN;   /* a class, an interface or a join of them */
    char rn[128];
    tc_sem *revm = (obj && e->nlist == 1 && e->list[0] && e->list[0]->kind == TC_E_UNARY &&
                    e->list[0]->op == TC_TOK_MINUS) ? member_type(cc, NULL, ib, "[-]", 3) : NULL;
    if (revm && revm->kind != TCS_FUNCTION) revm = NULL;
    for (int i = 0; i < e->nlist; i++) {
        tc_expr *ix = e->list[i];
        int rev = ix && ix->kind == TC_E_UNARY && ix->op == TC_TOK_MINUS;   /* `a[-i]`: the minus is reverse-index syntax, not negation */
        int builtin = ib->kind == TCS_ARRAY || ib->kind == TCS_STRING;
        if (rev && ib->kind == TCS_STRING && e->nlist == 2) {
            type_of(cc, ix->a);
            diag(cc, ix, TC_RULE_INDEX_NOT_UINT, "a slice endpoint is a forward 'uint' position: a reverse index takes one distance, 's[-i]'");
        }
        else if (rev && builtin) check_index_uint(cc, ix->a, type_of(cc, ix->a), "a reverse index distance");
        else if (rev && revm) type_of(cc, ix->a);
        else if (rev && obj && e->nlist == 1) {   /* a class with no `[-]`: no reverse index */
            type_of(cc, ix->a);
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "'%s' has no '[-]' operator: a reverse index needs one", index_recv_name(ib, rn, sizeof rn));
            return P(cc, TCS_ANY);
        }
        else if (i < 8 && ambiguous[i]) continue;
        else if (builtin) check_index_uint(cc, ix, type_of(cc, ix), "an index");
        else type_of(cc, ix);
    }
    if (unbound) {
        tc_sem *bound = generic_constraint(cc, unbound);
        if (bound && bound->kind == TCS_ANY)
            diag(cc, e, TC_RULE_GENERIC_MISSING_OPERATOR_CONSTRAINT, "a value of type parameter '%.*s' cannot be indexed: an inline interface bound is not resolved; declare the interface with 'type' and bound '%.*s' by its name",
                 unbound->namelen, unbound->name, unbound->namelen, unbound->name);
        else
            diag(cc, e, TC_RULE_GENERIC_MISSING_OPERATOR_CONSTRAINT, "a value of type parameter '%.*s' cannot be indexed: no bound of '%.*s' defines '[]'",
                 unbound->namelen, unbound->name, unbound->namelen, unbound->name);
        return P(cc, TCS_ANY);
    }
    int null_reported = 0;
    if (nullable_param || (base->kind == TCS_NULLABLE && !chain_null &&
                           (ib->kind == TCS_ARRAY || ib->kind == TCS_STRING || obj))) {
        diag(cc, e, TC_RULE_CALL_NULLABLE_CALLEE, "a nullable value is not indexed with '[]': test it for null or use '!' first");
        null_reported = 1;
    }
    if (chain_null || (null_reported && base->kind == TCS_NULLABLE)) base = ib;
    if (base->kind == TCS_STRING && e->nlist > 2)
        diag(cc, e, TC_RULE_INDEX_TOO_MANY, "strings support one index or a two-index slice");
    if (base->kind == TCS_ARRAY && e->nlist > 1)   /* arrays take a single index → TCE09017 */
        diag(cc, e, TC_RULE_INDEX_TOO_MANY, "arrays support only a single index");
    if ((base->kind == TCS_ARRAY || base->kind == TCS_STRING) && e->nlist == 0)
        diag(cc, e, TC_RULE_INDEX_TOO_MANY, "an index expression takes at least one index");
    if (base->kind == TCS_ARRAY) r = read_through(cc, base, base->elem);
    else if (base->kind == TCS_STRING) r = P(cc, TCS_STRING);   /* `s[i]` → one character, as a string */
    else if ((base->kind == TCS_NOMINAL || base->kind == TCS_JOIN || (base->kind == TCS_STRUCT && base->name && base->namelen)) &&
             cc->assign_index == (const void *)e && cc->assign_value) {
        /* `x[i, j] = v`: the `[]=` overload chosen by the indices and the value; the target's type is the setter's value parameter */
        tc_expr *val = (tc_expr *)cc->assign_value;
        int rev = e->nlist == 1 && e->list[0] && e->list[0]->kind == TC_E_UNARY && e->list[0]->op == TC_TOK_MINUS;
        tc_sem *rwm = rev ? member_type(cc, NULL, ib, "[-]=", 4) : NULL;
        const char *wop = rwm && rwm->kind == TCS_FUNCTION ? "[-]=" : "[]=";
        int wol = (int)strlen(wop);
        tc_expr *wargs[9]; tc_sem *wat[9]; int wna = e->nlist > 8 ? 8 : e->nlist;
        for (int i = 0; i < wna; i++) { wargs[i] = wol == 4 ? e->list[i]->a : e->list[i]; wat[i] = type_of(cc, wargs[i]); }
        wargs[wna] = val; wat[wna] = type_of(cc, val); wna++;
        tc_sem *m = member_type(cc, NULL, base, wop, wol);
        if (!m || m->kind != TCS_FUNCTION) {
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "'%s' has no '%s' operator: it cannot be assigned through an index", index_recv_name(base, rn, sizeof rn), wop);
            r = P(cc, TCS_ANY);
        } else {
            int open = operator_overloads_open(cc, e, base, wop, wol, wat, wna);
            tc_sem *wsig = resolve_method_call(cc, e, base, wop, wol, open ? NULL : wargs, wat, wna, 1);
            r = wsig && wsig->nmembers > 0 ? wsig->members[wsig->nmembers - 1] : m->members[m->nmembers - 1];
            if (!wsig) proto_operator_call(cc, e, base, wop, wol, wargs, wat, wna);
            if (wsig && wsig->nmembers > 0 && e->rmethod && ((tc_method *)e->rmethod)->ngenerics > 0) {   /* `fn []=<U>(k, v: U)`: the value parameter as bound */
                tc_method *wme = (tc_method *)e->rmethod;
                bind_method_generics(cc, e, wme, wsig, base, wargs, wat, wna);
                r = stamped_subst(cc, e, wme, r);
            }
            cc->assign_setter = 1;
        }
    }
    else if (revm) {                             /* `r[-i]` → the `[-]` operator, resolved and stamped like `[]` */
        tc_expr *rarg[1] = { e->list[0]->a }; tc_sem *rat[1] = { type_of(cc, e->list[0]->a) };
        tc_sem *rsig = resolve_method_call(cc, e, ib, "[-]", 3, rarg, rat, 1, 1);
        r = rsig ? rsig->elem : proto_operator_call(cc, e, ib, "[-]", 3, rarg, rat, 1);
        if (rsig && e->rmethod && ((tc_method *)e->rmethod)->ngenerics > 0) r = bind_method_generics(cc, e, (tc_method *)e->rmethod, rsig, ib, rarg, rat, 1);
    }
    else if (base->kind == TCS_NOMINAL || base->kind == TCS_JOIN) {   /* a class with an `[]` index operator — the overload chosen by the index types */
        tc_sem *iat[8]; int ina = e->nlist > 8 ? 8 : e->nlist;
        for (int i = 0; i < ina; i++) iat[i] = type_of(cc, e->list[i]);
        tc_sem *m = member_type(cc, NULL, base, "[]", 2);
        if (!m || m->kind != TCS_FUNCTION) {
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "'%s' has no '[]' operator: it cannot be indexed", index_recv_name(base, rn, sizeof rn));
            r = P(cc, TCS_ANY);
        } else {
            int open = operator_overloads_open(cc, e, base, "[]", 2, iat, ina);
            tc_sem *isig = resolve_method_call(cc, e, base, "[]", 2, open ? NULL : e->list, iat, ina, 1);
            r = isig ? isig->elem : proto_operator_call(cc, e, base, "[]", 2, e->list, iat, ina);
            if (isig && e->rmethod && ((tc_method *)e->rmethod)->ngenerics > 0) r = bind_method_generics(cc, e, (tc_method *)e->rmethod, isig, base, e->list, iat, ina);
        }
    } else if (base->kind == TCS_STRUCT && base->name && proto_method(cc, base, "[]", 2)) {
        r = proto_operator_call(cc, e, base, "[]", 2, e->list, NULL, e->nlist);
    } else {
        if (!is_open_index_base(base)) {
            char tn[128]; tc_sem_to_string(base, tn, sizeof tn);
            diag(cc, e, TC_RULE_EXPR_BAD_OPERAND, "'%s' has no '[]' operator: it cannot be indexed", tn);
        }
        r = P(cc, TCS_ANY);
    }
    if (chain_null && r->kind != TCS_ANY && r->kind != TCS_ERROR && r->kind != TCS_NULLABLE) r = tc_sem_nullable(cc->sem, r);   /* the chain's null */
    return r;
}

/* An operator of a struct prototype (`v[i, j]`, `v(a)`) applied to `na` written operands: the overload
 * that count reaches, its parameters judged, its own type parameters bound by the operands. `at` may be
 * NULL (the operands are typed here). The result type, or `any` after a count no overload accepts. */
tc_sem *proto_operator_call(tc_check *cc, tc_expr *e, tc_sem *base, const char *opn, int opl, tc_expr **args, tc_sem **at, int na) {
    tc_sem *m = proto_method_sig(cc, base, opn, opl, na);
    if (!m) {
        for (int i = 0; !at && i < na; i++) type_of(cc, args[i]);
        diag(cc, e, opn[0] == '[' ? TC_RULE_INDEX_TOO_MANY : TC_RULE_CALL_ARGUMENT_COUNT, "'%s' call argument count mismatch: got %d", opn, na);
        return P(cc, TCS_ANY);
    }
    tc_method *pme = proto_method_decl(cc, base, opn, opl, na);
    e->rmethod = pme;
    int own = pme && pme->ngenerics > 0;       /* `fn []<U>(k: U)`: the operands bind the operator's own type parameters */
    tc_sem *pat[8]; int pna = na > 8 ? 8 : na;
    for (int i = 0; i < na && i < m->nmembers; i++) {
        tc_sem *it = at ? at[i] : type_of(cc, args[i]);
        if (i < 8) pat[i] = it;
        int generic = own && mentions_method_generic(m->members[i], pme);
        if (!(generic && sem_has_channel(m->members[i])) &&
            !(generic ? tc_sem_assignable(cc->sem, it, m->members[i])
                      : arg_fits(cc, args[i], it, m, i)))
            diag(cc, e, TC_RULE_TYPE_MISMATCH, "argument %d not assignable to the parameter type", i + 1);
    }
    return own && pna <= m->nmembers ? bind_method_generics(cc, e, pme, m, base, args, pat, pna) : m->elem;
}

/* Spec 3.4.2, 3.9: the parameter type each argument of `new C(args)` is checked against. An `init` that
 * accepts this many arguments gives it; where several do, a position has a context when they all
 * declare the same type there. */
static void new_arg_context(tc_check *cc, tc_expr *e, tc_sem *cls, int na, tc_sem **ctx) {
    tc_sem *sigs[64]; int minar[64];
    for (int i = 0; i < na; i++) ctx[i] = NULL;
    int nc = method_overload_sigs(cc, e, cls, "init", 4, sigs, minar, 64), first = 1;
    for (int c = 0; c < nc; c++) {
        if (!sigs[c] || sigs[c]->kind != TCS_FUNCTION || e->nlist < minar[c] || e->nlist > sigs[c]->nmembers) continue;
        for (int i = 0; i < na; i++) {
            if (first) ctx[i] = sigs[c]->members[i];
            else if (ctx[i] && !same_type_ctx(cc, ctx[i], sigs[c]->members[i])) ctx[i] = NULL;
        }
        first = 0;
    }
}

/* `TC_E_NEW` */
static tc_sem *type_of_new(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    if (!e->type) {
        diag(cc, e, TC_RULE_NEW_MISSING_TYPE, "'new' must name the class it creates");
        for (int i = 0; i < e->nlist; i++) type_of(cc, e->list[i]);
        return r;
    }
    r = tc_lower_type_scoped(cc->sem, cc->scope, e->type);
    type_name_not_imported(cc, e->type);
    tc_sem *nat[16]; int nna = e->nlist > 16 ? 16 : e->nlist;
    const void *own_expect_node = cc->expect_node; void *own_expect_type = cc->expect_type;
    tc_sem *init_ctx[16];
    for (int i = 0; i < 16; i++) init_ctx[i] = NULL;
    if (r->kind == TCS_NOMINAL) { fn_args_context(cc, e, r, "init", 4, e->list, nna); new_arg_context(cc, e, r, nna, init_ctx); }
    for (int i = 0; i < e->nlist; i++) {                  /* ctor args: each is checked against its `init` parameter; an array fill takes the element type */
        tc_sem *pc = i < 16 ? init_ctx[i] : NULL;
        if (pc && e->list[i]->kind == TC_E_LAMBDA) cc->lam_expected = pc;
        if (pc && !tc_sem_contains_named(pc)) {
            if (joins_branches(e->list[i])) cc->join_expected = pc;
            cc->expect_node = e->list[i]; cc->expect_type = pc;
            if (pc->kind == TCS_FUNCTION) { cc->fnval_node = e->list[i]; cc->fnval_expected = pc; }
        }
        if (r->kind == TCS_ARRAY && i == 1) {
            cc->expect_node = e->list[i]; cc->expect_type = r->elem;
            if (joins_branches(e->list[i])) cc->join_expected = r->elem;
            if (e->list[i]->kind == TC_E_LAMBDA && r->elem->kind == TCS_FUNCTION) cc->lam_expected = r->elem;
        }
        tc_sem *t = type_of(cc, e->list[i]);
        if (i < 16) nat[i] = t;
        cc->lam_expected = NULL; cc->join_expected = NULL;
    }
    cc->expect_node = own_expect_node; cc->expect_type = own_expect_type;
    {                                            /* `new T` requires T to be a class */
        int is_class = 0, is_impl = 0;
        if (r->kind == TCS_NOMINAL) {
            tc_decl *nd = (tc_decl *)r->decl;
            is_class = nd && nd->kind == TC_D_TYPE && nd->aliased && nd->aliased->kind == TC_T_CLASS;
            is_impl = nd && nd->kind == TC_D_TYPE && nd->aliased && nd->aliased->kind == TC_T_IMPL;
        }
        if (is_impl)                             /* `new Self` in an impl body: no requirement names a constructor */
            diag(cc, e, TC_RULE_NEW_NOT_A_CLASS, "'new Self' in an impl: no host requirement establishes a constructor; return 'this' or take the object from the host");
        else if (!is_class && r->kind != TCS_ANY && r->kind != TCS_ERROR && r->kind != TCS_NAMED &&
            r->kind != TCS_ARRAY)                /* `new T[](n)` is valid array preallocation */
            diag(cc, e, TC_RULE_NEW_NOT_A_CLASS, "'new' requires a class type");
        /* TCE03004: `new Stack<int, string>()` for `Stack<T>` */
        if (is_class && e->type && e->type->ngargs > 0) {
            tc_decl *nd = (tc_decl *)r->decl;
            if (nd->ngenerics > 0 && e->type->ngargs != nd->ngenerics)
                diag(cc, e, TC_RULE_TYPE_ARGUMENT_COUNT, "type '%.*s' expects %d generic argument(s), got %d",
                     nd->namelen, nd->name, nd->ngenerics, e->type->ngargs);
            else if (nd->ngenerics == 0)
                diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "type '%.*s' does not accept generic arguments", nd->namelen, nd->name);
        }
        if (is_class) {
            /* `new` must match an `init` OVERLOAD's arity. Argument TYPES were already checked
             * downstream, but the COUNT was not: `new C()` on a class whose only `init` takes a
             * parameter was accepted, and every attribute that init would have assigned stayed
             * unset — the same hole TCE33001 closes from the declaration side, reached from the
             * call side instead. A default-valued parameter makes itself optional, so each
             * overload accepts a RANGE. */
            tc_type *cb = ((tc_decl *)r->decl)->aliased;
            int ninits = 0, fits = 0;
            for (int mi = 0; mi < cb->nmethods; mi++) {
                tc_method *im = &cb->methods[mi];
                if (im->namelen != 4 || memcmp(im->name, "init", 4) != 0) continue;
                ninits++;
                int required = 0;
                for (int pi = 0; pi < im->nparams; pi++) if (!im->params[pi].def) required++;
                if (e->nlist >= required && e->nlist <= im->nparams) fits = 1;
            }
            if (!ninits && e->nlist > 0)
                diag(cc, e, TC_RULE_NEW_NO_MATCHING_INIT, "class has no 'init' method, so 'new' cannot accept arguments");
            else if (ninits && !fits)
                diag(cc, e, TC_RULE_NEW_NO_MATCHING_INIT, "no 'init' overload accepts %d argument(s)", e->nlist);
        }
    }
    if (r->kind == TCS_ARRAY) {                  /* `new T[](length, fill)` */
        if (e->nlist != 2)
            diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "array allocation takes a length and a fill value");
        else {
            tc_sem *fill = type_of(cc, e->list[1]);
            if (!assignable_ctx(cc, e->list[1], fill, r->elem)) {
                diag(cc, e->list[1], fit_code(cc, e->list[1], fill, r->elem, TC_RULE_TYPE_MISMATCH), "the fill value does not fit the element type");
                diag_explain(cc, fill, r->elem);
            }
            tc_sem *st = nat[0];
            if (st->kind != TCS_UINT && st->kind != TCS_INT && st->kind != TCS_BYTE &&
                st->kind != TCS_ANY && st->kind != TCS_NAMED && st->kind != TCS_ERROR)
                diag(cc, e, TC_RULE_TYPE_MISMATCH, "array pre-allocation size must be an integer type");
        }
    }
    if (r->kind == TCS_NOMINAL && r->nmembers == 0) {   /* infer `new Point(1,2)` → Point<int> from init args, then from the context */
        tc_decl *cd = (tc_decl *)r->decl;
        if (cd && cd->kind == TC_D_TYPE && cd->ngenerics > 0 && cd->aliased) {
            int context = cc->expect_node == (const void *)e;
            tc_sem *want = context ? (tc_sem *)cc->expect_type : NULL;
            if (want && want->kind == TCS_NULLABLE) want = want->elem;
            if (want && (want->kind != TCS_NOMINAL || want->decl != (void *)cd || want->nmembers != cd->ngenerics)) want = NULL;
            tc_gbind binds[16]; int nb = cd->ngenerics > 16 ? 16 : cd->ngenerics;
            for (int g = 0; g < nb; g++) { binds[g].name = cd->generics[g].name; binds[g].len = cd->generics[g].namelen; binds[g].type = NULL; }
            for (int mi = 0; mi < cd->aliased->nmethods; mi++) {
                tc_method *im = &cd->aliased->methods[mi];
                if (!(im->namelen == 4 && memcmp(im->name, "init", 4) == 0) || im->nparams != nna) continue;
                for (int p = 0; p < nna && p < im->nparams; p++)
                    if (im->params[p].type) {
                        tc_sem *pt = lower_decl_type(cc, cd, im->params[p].type);
                        tc_unify(pt, nat[p], binds, nb); tc_unify_symbolic(pt, nat[p], binds, nb);
                    }
                break;
            }
            tc_sem *ga[16]; int unknown = 0;
            for (int i = 0; i < nna; i++) unknown |= nat[i] && (nat[i]->kind == TCS_ANY || nat[i]->kind == TCS_ERROR);
            for (int g = 0; g < nb; g++) {
                /* `new B([])`: the empty literal names no element type (spec 2.9.10). The context gives it,
                 * or the type argument is not inferred. */
                tc_expr *empty = NULL;
                for (int i = 0; i < nna && !empty && binds[g].type && binds[g].type->kind == TCS_NEVER; i++) empty = untyped_empty(e->list[i]);
                if (empty && want) binds[g].type = NULL;
                else if (empty) {
                    diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer type argument '%.*s' of '%.*s': an empty array literal names no element type; give it explicitly or from the context",
                         binds[g].len, binds[g].name, cd->namelen, cd->name);
                    binds[g].type = P(cc, TCS_ERROR);
                }
                ga[g] = binds[g].type ? binds[g].type : want ? want->members[g] : P(cc, TCS_NEVER);
                if (ga[g]->kind == TCS_NEVER && !binds[g].type && context && !unknown)
                    diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer type argument '%.*s' of '%.*s': give it explicitly or from the context",
                         binds[g].len, binds[g].name, cd->namelen, cd->name);
            }
            r = tc_sem_nominal_g(cc->sem, cd, cd->name, cd->namelen, ga, nb);
        }
    }
    if (r->kind == TCS_NOMINAL) check_instance_overloads(cc, r, e->line, e->col);
    if (r->kind == TCS_NOMINAL && !type_args_satisfy_bounds(cc, r))   /* `new Box<string>()` / inferred `new Box("a")` */
        diag(cc, e, TC_RULE_GENERIC_BOUND_NOT_SATISFIED, "type argument does not satisfy constraint");
    else if (r->kind == TCS_NOMINAL && !type_args_satisfy_opcons(cc, r))
        diag(cc, e, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint not satisfied by the type argument");
    if (r->kind == TCS_NOMINAL && e->nlist > 0) {   /* `new C(args)`: THE overload resolver picks the `init`, stamps it, validates the args (TCE09047) */
        tc_decl *cd = (tc_decl *)r->decl;
        if (cd && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_CLASS)
            resolve_method_call(cc, e, r, "init", 4, e->list, nat, nna, 0);
    } else if (r->kind == TCS_NOMINAL) {
        tc_decl *cd = (tc_decl *)r->decl;
        const tc_sem *tt = (const tc_sem *)cc->this_type;
        if (cd && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_CLASS &&
            !(tt && tt->decl == cd))
            for (int mi = 0; mi < cd->aliased->nmethods; mi++) {
                const tc_method *im = &cd->aliased->methods[mi];
                if (im->is_local && im->nparams == 0 && name_eq(im->name, im->namelen, "init", 4))
                    diag(cc, e, TC_RULE_CLASS_LOCAL_MEMBER, "cannot access local method 'init' from outside the class");
            }
    }
    return r;
}

/* 1 when `callee(…)` calls a `()` operator: a class, struct or interface value, or a type parameter bounded by one */
static int spawns_call_operator(tc_check *cc, tc_expr *callee) {
    if (!callee || callee->kind == TC_E_LAMBDA) return 0;
    tc_sem *t = type_of(cc, callee);
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (t && t->kind == TCS_NAMED && scope_param_in(cc, t, 0)) {
        tc_sem *b = generic_constraint(cc, t);
        if (b && b->kind == TCS_FUNCTION) return 0;
        t = call_receiver(cc, t, "()", 2);
    }
    return t && (t->kind == TCS_JOIN || (t->kind == TCS_NOMINAL && t->decl != &tc_b_coroutine));
}

/* 1 when `callee(…)` is `v.m(…)`: a method of a value (class, interface, struct prototype, built-in type), of a type parameter's bound, or a static method of a class */
static int spawns_named_method(tc_check *cc, tc_expr *callee) {
    if (!callee || callee->kind != TC_E_MEMBER || !callee->a) return 0;
    if (callee->a->kind == TC_E_IDENT && cc->scope) {
        tc_sym *s = tc_scope_lookup(cc->scope, callee->a->name, callee->a->namelen);
        if (s && s->kind == TC_SYM_TYPE && s->decl && s->decl->kind == TC_D_TYPE && s->decl->aliased &&
            s->decl->aliased->kind == TC_T_CLASS) {                     /* `Class.m(…)`: a static method */
            tc_type *ct = s->decl->aliased;
            for (int i = 0; i < ct->nmethods; i++)
                if (ct->methods[i].is_static && tc_method_answers_to(&ct->methods[i], callee->name, callee->namelen)) return 1;
            return 0;
        }
        if (s && s->kind != TC_SYM_VAR && s->kind != TC_SYM_PARAM) return 0;
    }
    tc_sem *t = type_of(cc, callee->a);
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (t && t->kind == TCS_NAMED && scope_param_in(cc, t, 0)) t = bound_receiver(cc, t, callee->name, callee->namelen);
    if (!t) return 0;
    if (t->kind == TCS_ARRAY || t->kind == TCS_STRING) return 1;
    if (t->kind == TCS_STRUCT) {
        for (int i = 0; i < t->nmembers; i++)
            if (name_eq(t->fnames[i], t->fnamelens[i], callee->name, callee->namelen)) return 0;
        return t->name && proto_method(cc, t, callee->name, callee->namelen) != NULL;
    }
    if (t->kind != TCS_NOMINAL || !t->decl) return 0;
    tc_decl *d = (tc_decl *)t->decl;
    if (!d->aliased) return 1;
    return nominal_has_method(cc, d, callee->name, callee->namelen, 0) ||
           proto_method(cc, t, callee->name, callee->namelen) != NULL;
}

/* A spawned function has no `mut` parameter, however the call names it (TCE34001). `call` is typed. */
static void check_spawn_entry(tc_check *cc, const tc_expr *at, const tc_expr *call) {
    if (!call || call->kind != TC_E_CALL || !call->a) return;
    const tc_expr *c = call->a;
    const tc_decl *d = (const tc_decl *)call->rdecl;
    if (!d && (c->kind == TC_E_IDENT || c->kind == TC_E_MEMBER)) d = c->rfn;
    int found = 0;
    if (d && d->kind == TC_D_FN) {
        for (int i = 0; i < d->nparams; i++) found |= d->params[i].is_mut;
    } else if (c->kind == TC_E_LAMBDA) {
        for (int i = 0; i < c->nparams; i++) found |= c->params[i].is_mut;
    } else {
        tc_sem *s = (tc_sem *)c->sem;
        while (s && s->kind == TCS_NULLABLE) s = s->elem;
        if (s && s->kind == TCS_NAMED) s = generic_constraint(cc, s);
        for (int i = 0; s && s->kind == TCS_FUNCTION && i < s->nmembers; i++) found |= tc_sem_param_mut(s, i);
    }
    if (found) diag(cc, at, TC_RULE_PROCESS_MUT_PARAMETER, "cannot spawn a function with a 'mut' parameter");
}

/* `TC_E_SPAWN`: `spawn f(...)` → process<ReturnType> */
static tc_sem *type_of_spawn(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    if (e->a && e->a->kind != TC_E_CALL)        /* `spawn` requires a function *call* */
        diag(cc, e, TC_RULE_SYNTAX_INVALID_SOURCE, "'spawn' requires a function call");
    else if (e->a && e->a->a && e->a->a->kind == TC_E_IDENT && cc->scope) {   /* spawned fn can't have `mut` params */
        tc_sym *fs = tc_scope_lookup(cc->scope, e->a->a->name, e->a->a->namelen);
        tc_decl *fd = fs && fs->kind == TC_SYM_FN ? fs->decl : NULL;
        if (fd && fd->is_cfn)
            diag(cc, e, TC_RULE_PROCESS_INVALID_ENTRY, "cannot spawn a coroutine function — spawn a plain fn");
        if (!fd) {                                          /* a function VALUE (local closure, parameter): its type carries cfn-ness */
            tc_sem *cs = type_of(cc, e->a->a);
            if (cs && cs->kind == TCS_FUNCTION && cs->flag) diag(cc, e, TC_RULE_PROCESS_INVALID_ENTRY, "cannot spawn a coroutine function — spawn a plain fn");
        }
    }
    else if (e->a && e->a->a && e->a->a->kind == TC_E_LAMBDA) {   /* spawned LAMBDA: same rules */
        tc_expr *lam = e->a->a;
        cc->spawn_lambda = lam;                                    /* it may wait: it is not the owner (TCE34014) */
        if (lam->is_cfn) diag(cc, e, TC_RULE_PROCESS_INVALID_ENTRY, "cannot spawn a coroutine function — spawn a plain fn");
    }
    cc->spawn_call = e->a;
    tc_sem *inner = e->a ? type_of(cc, e->a) : P(cc, TCS_VOID);
    cc->spawn_call = NULL;
    if (inner && inner->kind == TCS_TUPLE)
        diag(cc, e, TC_RULE_PROCESS_INVALID_ENTRY, "cannot spawn a function with a tuple result - return a struct instead");
    if (e->a && e->a->kind == TC_E_CALL && e->a->a && e->a->a->kind == TC_E_MEMBER && e->a->a->rextern)
        diag(cc, e, TC_RULE_PROCESS_INVALID_ENTRY, "cannot spawn an extern function - wrap the call in a lambda");
    check_spawn_entry(cc, e, e->a);
    if (e->a && e->a->kind == TC_E_CALL)
        for (int i = 0; i < e->a->nlist; i++) {
            tc_expr *arg = e->a->list[i];
            if (arg->kind == TC_E_IDENT && arg->sem && !sem_sendable((tc_sem *)arg->sem) && tc_in_when_body(cc)) {
                const tc_sym *as = tc_scope_lookup(cc->scope, arg->name, arg->namelen);
                for (const tc_scope *q = cc->scope; as && q; q = q->parent)
                    if (tc_scope_lookup_local((tc_scope *)q, arg->name, arg->namelen) == as) {
                        if (q->when_body && as->kind == TC_SYM_PARAM)
                            diag(cc, arg, TC_RULE_SHARED_PAYLOAD_ESCAPE, "the owner's payload '%.*s' cannot reach a spawned process", arg->namelen, arg->name);
                        break;
                    }
            }
            if (sem_is_builtin((tc_sem *)arg->sem, &tc_b_inbox) && arg->kind == TC_E_IDENT &&
                flow_inbox_claimed(cc, arg))
                diag(cc, arg, TC_RULE_INBOX_LIVE_RECEIVER, "'%.*s' may be claimed by this process: another process cannot receive from it",
                     arg->namelen, arg->name);
        }
    if (e->a && e->a->kind == TC_E_CALL && (spawns_call_operator(cc, e->a->a) || spawns_named_method(cc, e->a->a)))
        diag(cc, e, TC_RULE_PROCESS_SPAWN_METHOD, "'spawn' takes a call of a function or a lambda, not a method call - wrap the call in a lambda");
    r = builtin_nom(cc, &tc_b_process, "process", 7, &inner, 1);
    return r;
}

/* `TC_E_CHANNEL`: `channel<T>(cap?)` → channel<T> */
static tc_sem *type_of_channel(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    check_type_ann(cc, e->type);
    if (e->type && e->type->kind == TC_T_TUPLE)
        diag_at(cc, e->type->line, e->type->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not a type argument");
    tc_sem *el = e->type ? tc_lower_type_scoped(cc->sem, cc->scope, e->type) : P(cc, TCS_ANY);
    if (e->type) check_channel_elem(cc, el, e->type->line, e->type->col);
    check_channel_capacity(cc, e->a);
    if (e->mode == 2) {                           /* an `inbox<T>(cap)` checked once already */
        if (cc->inbox_ctor_ok != (const void *)e)
            diag(cc, e, TC_RULE_INBOX_NOT_DESTRUCTURED, "an inbox is destructured where it is made: 'let (tx, rx) = inbox<T>(cap)'");
        tc_sem *pair[2] = { builtin_nom(cc, &tc_b_sender, "sender", 6, &el, 1), builtin_nom(cc, &tc_b_inbox, "inbox", 5, &el, 1) };
        return tc_sem_tuple(cc->sem, pair, 2);
    }
    r = builtin_nom(cc, &tc_b_channel, "channel", 7, &el, 1);
    return r;
}

/* `TC_E_COROUTINE`: `coro f` → the instance type of f */
static tc_sem *type_of_coroutine(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    void *sv_callee = cc->callee_ident;
    if (e->a && e->a->kind == TC_E_IDENT && cc->scope) {   /* the name is typed as a callee is: a nested `cfn` may be used here (the value never
                                                            * escapes), and a generic one is instantiated below, not as a function value */
        tc_sym *ns = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        cc->callee_ident = e->a;
        if (ns && ns->kind == TC_SYM_FN && ns->decl && ns->decl->kind == TC_D_FN && ns->decl->is_nested) e->a->rdecl = ns->decl;
    }
    tc_sem *fn = e->a ? type_of(cc, e->a) : P(cc, TCS_ANY);
    cc->callee_ident = sv_callee;
    if (fn && fn->kind == TCS_NAMED && scope_param_in(cc, fn, 0)) {   /* `coro f` with `f: F`: only a `cfn` bound proves it */
        tc_sem *bound = generic_constraint(cc, fn);
        if (bound && bound->kind == TCS_FUNCTION && bound->flag) fn = bound;
        else {
            diag(cc, e, TC_RULE_COROUTINE_NOT_A_COROUTINE, "'coro' requires a coroutine function (cfn): a value of type parameter '%.*s' is one only under a 'cfn' bound", fn->namelen, fn->name);
            return P(cc, TCS_ERROR);
        }
    }
    else if (fn && fn->kind != TCS_ANY && fn->kind != TCS_ERROR && fn->kind != TCS_NAMED && !(fn->kind == TCS_FUNCTION && fn->flag))
        diag(cc, e, TC_RULE_COROUTINE_NOT_A_COROUTINE, "'coro' requires a coroutine function (cfn)");
    if (e->a && e->a->kind == TC_E_IDENT && cc->scope && fn && fn->kind == TCS_FUNCTION) {   /* a generic cfn is instantiated by its type arguments, never inferred */
        tc_sym *s = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        tc_decl *d = s && s->kind == TC_SYM_FN ? (s->decl ? s->decl : (s->noverloads > 0 ? s->overloads[0] : NULL)) : NULL;
        if (d && d->ngenerics > 0) {
            if (e->a->ntlist == 0)
                diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer the type arguments of a generic coroutine function - write 'coro %.*s<...>'", e->a->namelen, e->a->name);
            else {
                tc_gbind binds[16]; int nb = d->ngenerics > 16 ? 16 : d->ngenerics;
                for (int g = 0; g < nb; g++) { binds[g].name = d->generics[g].name; binds[g].len = d->generics[g].namelen;
                                               binds[g].type = g < e->a->ntlist ? tc_lower_type_scoped(cc->sem, cc->scope, e->a->tlist[g]) : NULL; }
                fn = tc_subst(cc->sem, fn, binds, nb);
            }
        }
    }
    if (fn && fn->kind == TCS_FUNCTION && fn->flag)     /* an instance's type carries the plain signature */
        fn = tc_sem_function_rebuild(cc->sem, fn, fn->members, fn->elem, 0);
    r = builtin_nom(cc, &tc_b_coroutine, "coro", 4, &fn, 1);
    return r;
}

/* What a `yield` of a cfn with these parameters evaluates to: nothing, the one input, or all of them */
tc_sem *coro_input_sem(tc_check *cc, tc_sem **params, int n) {
    return n == 0 ? P(cc, TCS_VOID) : n == 1 ? params[0] : tc_sem_tuple(cc->sem, params, n);
}

/* `TC_E_YIELD`: `yield v` in a cfn — v must fit the coroutine's result type; the expression is the resume input */
static tc_sem *type_of_yield(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    if (!cc->in_cfn)
        diag(cc, e, TC_RULE_COROUTINE_YIELD_OUTSIDE, "'yield' can only be used in a coroutine function (cfn)");
    tc_sem *yt = (tc_sem *)cc->cur_ret;
    if (e->a) {
        cc->tail_node = e->a;
        tc_sem *vt = type_of(cc, e->a);
        if (yt && yt->kind != TCS_VOID && yt->kind != TCS_ANY && yt->kind != TCS_NAMED &&
            !assignable_ctx(cc, e->a, vt, yt))
            diag(cc, e, TC_RULE_TYPE_MISMATCH, "yield value type does not match the coroutine's yield type");
        else if (yt && yt->kind != TCS_VOID && yt->kind != TCS_ANY && names_scope_param(cc, yt, 0) && !strict_generic_ret(cc, e->a, vt, yt)) {   /* a `T` yield is a T for every instantiation */
            diag(cc, e, TC_RULE_TYPE_MISMATCH, "yielded value is not the yield type for every instantiation of the type parameter it names");
            diag_explain(cc, vt, yt);
        }
        if ((!yt || yt->kind == TCS_VOID || yt->kind == TCS_ANY) && !join_unknown(cc, vt)) {   /* no declared yield type → infer */
            int lit = is_int_literal(e->a) || is_float_literal(e->a);
            if (cc->yield_lub) {
                tc_expr *ue = (tc_expr *)cc->yield_empty;
                tc_sem *lub = join_untyped_empty(cc, &ue, (tc_sem *)cc->yield_lub, e->a, vt);
                cc->yield_empty = ue;
                if (!lub) lub = join_types(cc, (tc_sem *)cc->yield_lub, vt);
                if (lub->kind == TCS_ERROR) {
                    tc_sem *ad = num_literal_join((tc_expr *)cc->yield_lit, (tc_sem *)cc->yield_lub, e->a, vt);
                    if (ad) { lub = ad; check_literal_range(cc, e->a, ad->kind); }
                }
                if (lub->kind == TCS_ERROR) { tc_sem *ci = join_nominals(cc, (tc_sem *)cc->yield_lub, vt); if (ci) lub = ci; }
                if (lub->kind == TCS_ERROR) diag(cc, e, TC_RULE_FUNCTION_NO_COMMON_RESULT_TYPE, "yielded values have no common type - the yield type cannot be inferred");
                else cc->yield_lub = lub;
                cc->yield_lit = cc->yield_lit && lit ? (is_float_literal((tc_expr *)cc->yield_lit) ? cc->yield_lit : e->a) : NULL;
            } else { cc->yield_lub = vt; cc->yield_lit = lit ? e->a : NULL; cc->yield_empty = untyped_empty(e->a) ? e->a : NULL; }
        }
    } else if (yt && yt->kind != TCS_VOID && yt->kind != TCS_ANY)
        diag(cc, e, TC_RULE_COROUTINE_MISSING_YIELD_VALUE, "coroutine must yield a value");
    r = cc->in_cfn && cc->coro_input ? (tc_sem *)cc->coro_input : P(cc, TCS_VOID);
    if (r->kind == TCS_TUPLE && cc->dropped_expr != e && cc->destructured != e)
        diag(cc, e, TC_RULE_TUPLE_NOT_DESTRUCTURED, "a yield with several inputs is taken apart at once: write 'let (a, b) = yield v'");
    return r;
}

/* `TC_E_DO`: `do { … }` expression: its value = LUB of its returns */
static tc_sem *type_of_do(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    r = P(cc, TCS_ANY);
    if (e->block) {
        int sc = cc->collecting; void *scd = cc->collected, *scl = cc->collected_lit, *scl_e = cc->collected_empty;
        cc->collecting = 1; cc->collected = NULL; cc->collected_empty = NULL;    /* a do-expr `return` *yields* the do-expr value */
        int sav_depth = cc->loopdepth, sav_in_do = cc->in_do, sav_do_tail = cc->do_tail, sav_clash = cc->do_clash;
        cc->loopdepth = 0; cc->in_do = 1; cc->do_tail = cc->tail_node == (const void *)e; cc->do_clash = 0;
        void *dead = flow_enter_body(cc, e->block->flow);   /* a dead do block still has the type of its returns */
        check_block(cc, e->block, cc->scope, NULL);
        if (cc->do_clash) diag(cc, e, TC_RULE_EXPR_NO_COMMON_TYPE, "the do-expression's returned values have no common type");
        cc->loopdepth = sav_depth; cc->in_do = sav_in_do; cc->do_tail = sav_do_tail; cc->do_clash = sav_clash;
        int falls_off = flow_reachable(cc, e->end_flow);
        flow_leave_body(cc, dead);
        r = cc->collected ? (tc_sem *)cc->collected                 /* no `return`: no value */
          : !falls_off ? P(cc, TCS_NEVER) : P(cc, TCS_VOID);
        e->empty_lit = untyped_empty(cc->collected ? cc->collected_empty : NULL);
        cc->collecting = sc; cc->collected = scd; cc->collected_lit = scl; cc->collected_empty = scl_e;
        tc_stmt *last = e->block->nstmts > 0 ? e->block->stmts[e->block->nstmts - 1] : NULL;
        if (stmt_has_return(e->block) && !(last && last->kind == TC_S_EXPR) && falls_off)
            diag(cc, e, TC_RULE_DO_MISSING_RETURN, "not all paths in the do-expression return a value");   /* mixed returns */
    }
    return r;
}

/* `TC_E_LAMBDA`: fn(params) -> ret = body / { … } */
static tc_sem *fn_context(tc_sem *t) {
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    return t && t->kind == TCS_FUNCTION ? t : NULL;
}

static tc_sem *type_of_lambda(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    check_dup_params(cc, e->params, e->nparams, e->line, e->col);   /* TCE05006 */
    for (int i = 0; i < e->nparams; i++)
        if (e->params[i].def) { diag(cc, e, TC_RULE_FUNCTION_INTERFACE_DEFAULT, "a lambda cannot declare a default parameter value"); break; }
    { int rp, rk;
      if (e->rest_done || rest_group_of(e->params, e->nparams, &rp, &rk))
          diag(cc, e, TC_RULE_FUNCTION_REST_CONTEXT, "a lambda cannot declare a rest group"); }
    /* contextual typing: an inferred param adopts the expected fn's param type (set by the
     * caller before type_of), so the body sees concrete field types (`p.x` → f32, not any) */
    tc_sem *lexp = (tc_sem *)cc->lam_expected; cc->lam_expected = NULL;
    if (!lexp && cc->expect_node == (const void *)e) lexp = fn_context((tc_sem *)cc->expect_type);
    tc_scope *save = cc->scope;
    tc_scope *ls = tc_scope_new(cc->scratch, save);
    ls->arena_body = e->mode == 9 ? e->mode : 0;
    ls->fn_boundary = 1;                         /* captures cross this */
    if (cc->when_pending) { ls->when_body = 1; cc->when_pending = 0; }   /* a `when` body: captures must be sendable */
    if (cc->spawn_lambda == (const void *)e) { ls->spawn_body = 1; cc->spawn_lambda = NULL; }   /* a process of its own */
    tc_sem *local_pr[64]; int n = e->nparams;
    tc_sem **pr = n <= 64 ? local_pr : malloc(sizeof(*pr) * (size_t)n);
    if (!pr) abort();
    for (int i = 0; i < n; i++) {
        tc_sem *pt = e->params[i].type ? tc_lower_type_scoped(cc->sem, ls, e->params[i].type)
                   : (lexp && lexp->kind == TCS_FUNCTION && i < lexp->nmembers && lexp->members[i]->kind != TCS_NAMED ? lexp->members[i] : P(cc, TCS_ANY));
        pr[i] = pt;
        if (!e->params[i].type) e->params[i].sem = pt;   /* codegen types an inferred param from this stamp */
        if (e->params[i].name) { tc_sym *y = tc_scope_add(ls, TC_SYM_PARAM, e->params[i].name, e->params[i].namelen, NULL);
            y->flow_origin = &e->params[i]; y->type = pt; y->fixed = !e->params[i].is_mut; }
    }
    cc->scope = ls;
    check_callable_annotations(cc, e->params, e->nparams, e->type);
    if (e->type) check_guard_result(cc, e->params, e->nparams, e->type);
    cc->scope = save;
    tc_sem *ret = e->type ? tc_lower_type_scoped(cc->sem, ls, e->type) :
        (e->mode == 9 && lexp ? lexp->elem : NULL);
    if (!ret && lexp && lexp->kind == TCS_FUNCTION && lexp->elem &&           /* contextual typing: a block body's returns
                                                                              * are checked against the expected result */
        lexp->elem->kind != TCS_NAMED && lexp->elem->kind != TCS_ANY && lexp->elem->kind != TCS_ERROR &&
        !tc_sem_contains_named(lexp->elem) && e->block)
        ret = lexp->elem;
    cc->scope = ls;
    void *savret = cc->cur_ret; cc->cur_ret = ret;
    int sav_cfn2 = cc->in_cfn; cc->in_cfn = e->is_cfn;   /* a `cfn` lambda's body may yield */
    void *sav_yl = cc->yield_lub, *sav_yl_e = cc->yield_empty; cc->yield_lub = NULL; cc->yield_empty = NULL;
    void *sav_ci = cc->coro_input;
    cc->coro_input = e->is_cfn ? coro_input_sem(cc, pr, n) : NULL;
    /* A lambda's `return`s belong to the LAMBDA. The enclosing function may be having its
     * own return type inferred (cc->collecting), and every `return` seen while collecting
     * is joined into that inference — so `fn t(mut rn: U) { let k = fn(e: E) -> string
     * { return keyOf(e) } … }` inferred `t` as `-> string` and no longer matched a
     * `fn (mut U) -> void` parameter (161 layered-corpus programs, all `new TestUnit(…)`).
     * Nested `fn` declarations already suspend collection (TC_S_FNDECL); lambdas must too. */
    int sav_collecting = cc->collecting; void *sav_collected = cc->collected, *sav_clit = cc->collected_lit, *sav_clit_e = cc->collected_empty;
    cc->collecting = 0;

    /* A lambda body is a NEW FUNCTION, so the enclosing loop is not reachable from inside it:
     * `for … { let f = fn() { break } }` has no loop to break out of. Without this the counter
     * leaks in, the checker believes it is inside a loop, and the `break` lowers to nothing at
     * all — the programmer writes a control-flow statement and gets silence (spec: Control Flow,
     * TCE09045). */
    int sav_loopdepth = cc->loopdepth; cc->loopdepth = 0;
    int sav_in_do = cc->in_do; cc->in_do = 0;

    tc_sem *rret = ret;
    cc->lambda_depth++;
    if (e->a) {                                 /* `= expr` body → TCE30001 */
        tc_mark_inbox_use(e->a, 2);
        cc->tail_node = e->a;
        fn_value_context(cc, e->a, ret ? ret : lexp && lexp->kind == TCS_FUNCTION ? lexp->elem : NULL);
        tc_sem *bt = type_of(cc, e->a);
        if (ret && ret->kind != TCS_ANY && !assignable_ctx(cc, e->a, bt, ret))
            diag(cc, e->a, e->mode == 9 ? TC_RULE_TYPE_MISMATCH : fit_code(cc, e->a, bt, ret, TC_RULE_TYPE_MISMATCH), "lambda body not assignable to the declared return type");
        else if (ret && names_scope_param(cc, ret, 0) && !strict_generic_ret(cc, e->a, bt, ret)) {   /* `-> T` is a T for every instantiation */
            diag(cc, e->a, TC_RULE_TYPE_MISMATCH, "lambda body is not the result type for every instantiation of the type parameter it names");
            diag_explain(cc, bt, ret);
        }
        if (!rret && lexp && lexp->kind == TCS_FUNCTION && lexp->elem) {   /* a bare literal body takes the expected result type */
            tc_sem *want = lexp->elem->kind == TCS_NULLABLE ? lexp->elem->elem : lexp->elem;
            if (num_literal_join(e->a, bt, NULL, want) == want) rret = lexp->elem;
            if (want->kind == TCS_ARRAY && e->a->kind == TC_E_ARRAY && e->a->nlist == 0) rret = lexp->elem;
        }
        if (!rret) rret = bt;
    } else if (e->block) {
        if (!ret) { cc->collecting = 1; cc->collected = NULL; cc->collected_lit = NULL; cc->collected_empty = NULL; }   /* no annotation: the result is the join of its returns */
        else cc->collecting = 0;
        void *dead = flow_enter_body(cc, e->block->flow);   /* a lambda made in dead code is checked like any other */
        check_block_in(cc, e->block, ls, ret);  /* returns checked inside (TCE30001) */
        if (!rret) rret = e->is_cfn && cc->yield_lub ? cfn_result(cc)
                        : cc->collected ? (tc_sem *)cc->collected
                        : !flow_reachable(cc, e->end_flow) ? P(cc, TCS_NEVER) : P(cc, TCS_VOID);
        if (e->mode != 9)      /* a message builder reports its own missing return */
            check_body_end(cc, rret, e->is_cfn, e->end_flow, e->line, e->col);
        flow_leave_body(cc, dead);
    }
    if (e->is_cfn) check_cfn_body(cc, e->block, e->line, e->col);
    if (e->shared_init) check_spawn_entry(cc, e, e->a);
    if (!ret && !lexp &&
        check_result_has_type(cc, untyped_empty(e->a ? e->a : !e->block ? NULL : e->is_cfn && cc->yield_lub ? cc->yield_empty
                                                : cc->collected ? cc->collected_empty : NULL), e->line, e->col))
        rret = P(cc, TCS_ERROR);                                /* spec 3.4.4: an untyped empty result has no type */
    cc->coro_input = sav_ci;
    cc->lambda_depth--;
    cc->collecting = sav_collecting; cc->collected = sav_collected; cc->collected_lit = sav_clit; cc->collected_empty = sav_clit_e;
    cc->loopdepth = sav_loopdepth; cc->in_do = sav_in_do;
    cc->cur_ret = savret;
    cc->in_cfn = sav_cfn2;
    cc->yield_lub = sav_yl; cc->yield_empty = sav_yl_e;
    cc->scope = save;
    if (e->ret_const && rret) rret = tc_sem_const(cc->sem, rret);
    r = tc_lower_function_scoped(cc->sem, ls, e->params, pr, n, e->type,
                                  rret ? rret : P(cc, TCS_ANY), e->is_cfn);
    if (pr != local_pr) free(pr);
    return r;
}

/* `TC_E_LETIN`: `let x = … in body` */
static tc_sem *type_of_letin(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_scope *save = cc->scope;
    tc_scope *ls = tc_scope_new(cc->scratch, save);
    cc->scope = ls;
    int tail = cc->tail_node == (const void *)e;
    if (e->block) check_s_let(cc, e->block, ls, NULL);
    if (tail) cc->tail_node = e->a;
    r = e->a ? type_of(cc, e->a) : P(cc, TCS_ANY);
    e->empty_lit = untyped_empty(e->a);
    if (!tail && r->kind == TCS_TUPLE) tuple_kept(cc, e->a);
    cc->scope = save;
    return r;
}

/* `TC_E_IF`: if-expr: LUB of branches (+ flow narrowing) */
static tc_sem *type_of_if(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *want = (tc_sem *)cc->join_expected; cc->join_expected = NULL;   /* the target, when the branches have one */
    int hint = cc->join_hint_node == (const void *)e;
    int tail = cc->tail_node == (const void *)e;
    if (e->a) cond_operand_ok(cc, e->a, type_of(cc, e->a), "a condition", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);
    if (tail) cc->tail_node = e->b;
    if (e->b && e->b->kind == TC_E_LAMBDA && fn_context(want)) cc->lam_expected = fn_context(want);
    tc_sem *t = type_of(cc, e->b);      /* each branch's uses sit on their own edge */
    if (!tail && t->kind == TCS_TUPLE) tuple_kept(cc, e->b);
    if (!e->c) diag(cc, e, TC_RULE_EXPR_IF_MISSING_ELSE, "an 'if' expression ends with 'else'");
    if (e->c) {
        if (tail) cc->tail_node = e->c;
        if (e->c->kind == TC_E_LAMBDA && fn_context(want)) cc->lam_expected = fn_context(want);
        tc_sem *et2 = type_of(cc, e->c);
        if (!tail && et2->kind == TCS_TUPLE) tuple_kept(cc, e->c);
        tc_expr *ue = untyped_empty(e->b) ? e->b : NULL;
        tc_sem *lub = join_untyped_empty(cc, &ue, t, e->c, et2);
        e->empty_lit = untyped_empty(lub && lub->kind != TCS_ERROR ? ue : NULL);
        if (!lub) lub = join_types(cc, t, et2);
        if (lub->kind == TCS_ERROR) {
            tc_sem *ad = num_literal_join(e->b, t, e->c, et2);
            if (ad) { lub = ad; check_literal_range(cc, e->b, ad->kind); check_literal_range(cc, e->c, ad->kind); }
        }
        if (lub->kind == TCS_ERROR) { tc_sem *ci = join_nominals(cc, t, et2); if (ci) lub = ci; }
        if (lub->kind == TCS_ERROR && want && !hint) {       /* an expected type checks each branch instead of a common type */
            if (t->kind != TCS_ERROR && !assignable_ctx(cc, e->b, t, want))
                diag(cc, e->b, fit_code(cc, e->b, t, want, TC_RULE_TYPE_MISMATCH), "branch not assignable to the expected type");
            if (et2->kind != TCS_ERROR && !assignable_ctx(cc, e->c, et2, want))
                diag(cc, e->c, fit_code(cc, e->c, et2, want, TC_RULE_TYPE_MISMATCH), "branch not assignable to the expected type");
            lub = want;
        } else if (lub->kind == TCS_ERROR && want &&         /* a hint adapts the branches' literals; the common type stays the rule */
                   assignable_ctx(cc, e->b, t, want) && assignable_ctx(cc, e->c, et2, want)) lub = want;
        if (lub->kind == TCS_ERROR && t->kind != TCS_ERROR && et2->kind != TCS_ERROR)
            diag(cc, e, TC_RULE_EXPR_NO_COMMON_TYPE, "if-expression branches have no common type");
        t = lub;
    }
    r = t; return r;
    return r;
}

/* Is the code being checked inside a `when` body, so that its owner runs it? A lambda spawned
 * from the body is a process of its own and is not. */
int tc_scope_in_when_body(const tc_scope *q) {
    for (; q; q = q->parent) {
        if (q->spawn_body) return 0;
        if (q->when_body) return 1;
    }
    return 0;
}

int tc_in_when_body(tc_check *cc) { return tc_scope_in_when_body(cc->scope); }

/* `TC_E_WHEN`: `when h as x { … }` / `when h as x => expr`. The handle must be a shared<T>; the
 * body lambda's param takes T; captures (TCE34012, in type_of_ident) and the expression form's
 * result (TCE34013) must be sendable. The node then stands for `h.mb.send(body)`
 * (std.concurrent.shared), built here and typed as an ordinary method call so codegen lowers
 * exactly what the checker resolved. */
static tc_sem *type_of_with(tc_check *cc, tc_expr *e) {
    if (!e->a) return P(cc, TCS_ERROR);
    int member = e->a->kind == TC_E_MEMBER;
    tc_sem *h = type_of(cc, member ? e->a->a : e->a);
    if (!member || !name_eq(e->a->name, e->a->namelen, "send", 4) || !h || h->kind != TCS_NOMINAL || h->nmembers != 1 ||
        (h->decl != &tc_b_channel && h->decl != &tc_b_sender)) {
        if (h && h->kind != TCS_ERROR && h->kind != TCS_ANY)
            diag(cc, e->a, TC_RULE_BUILDER_INVALID_TARGET, "the target of a message builder must be the 'send' of a channel or sender");
        return P(cc, TCS_ERROR);
    }
    tc_sem *payload = h->members[0];
    tc_sem *fn = member_type(cc, e->a, h, "send", 4);
    cc->lam_expected = tc_sem_function(cc->sem, NULL, 0, payload, 0);
    type_of(cc, e->b); cc->lam_expected = NULL;
    if (e->b->block && flow_reachable(cc, e->b->end_flow))
        diag(cc, e, TC_RULE_FUNCTION_MISSING_RETURN, "missing return: a message builder must return its message on every path");
    return fn && fn->kind == TCS_FUNCTION ? fn->elem : P(cc, TCS_ERROR);
}

/* A number, a bool or an enum, nullable or not: what a detached result may hold (spec 3.10.4). */
static int sem_basic(const tc_sem *t) {
    if (!t) return 0;
    switch (t->kind) {
        case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_F32: case TCS_F64: case TCS_BOOL: return 1;
        case TCS_NULLABLE: return sem_basic(t->elem);
        case TCS_NOMINAL: {
            const void *d = t->decl;
            if (d == (const void *)&tc_b_chanstatus || d == (const void *)&tc_b_procstatus) return 1;
            const tc_decl *td = (const tc_decl *)d;
            return td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_ENUM;
        }
        default: return 0;
    }
}

static int sem_basic_struct(const tc_sem *t) {
    if (!t || t->kind != TCS_STRUCT) return 0;
    for (int i = 0; i < t->nmembers; i++) if (!sem_basic(t->members[i])) return 0;
    return 1;
}

/* Is every result of `x` a newly constructed container the owner keeps no alias to? */
static int when_result_fresh(const tc_expr *x) {
    if (!x) return 0;
    const tc_sem *t = (const tc_sem *)x->sem;
    switch (x->kind) {
        case TC_E_IF: return x->c && when_result_fresh(x->b) && when_result_fresh(x->c);
        case TC_E_MATCH:
            for (int i = 0; i < x->ncases; i++) if (!when_result_fresh(x->cases[i].body)) return 0;
            return x->ncases > 0;
        case TC_E_STRUCT: return sem_basic_struct(t);
        case TC_E_ARRAY:
            if (!t || t->kind != TCS_ARRAY) return 0;
            for (int i = 0; i < x->nlist; i++) {
                const tc_expr *el = x->list[i];
                if (sem_basic(t->elem)) continue;
                if (el->kind == TC_E_UNARY && el->op == TC_TOK_ELLIPSIS) return 0;
                if (el->kind != TC_E_STRUCT || !sem_basic_struct((const tc_sem *)el->sem)) return 0;
            }
            return x->nlist > 0;
        default: return 0;
    }
}

static tc_sem *type_of_when(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    tc_sem *h = e->a ? type_of(cc, e->a) : P(cc, TCS_ERROR);
    int is_shared = sem_std_shared(h);
    if (!is_shared || !e->b) {
        if (h && h->kind != TCS_ERROR) diag(cc, e->a ? e->a : e, TC_RULE_SHARED_NOT_A_HANDLE, "'when' needs a shared<T> handle");
        return r;
    }
    if (e->mode && tc_in_when_body(cc))                    /* an owner never waits: no deadlock between owners */
        diag(cc, e, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: a 'when' expression here would make its owner wait "
             "for another owner's answer - send a 'when' statement instead");
    tc_sem *pr1[1] = { h->members[0] };
    uint8_t binder_mut[1] = { 1 };
    cc->lam_expected = tc_sem_function_contract(cc->sem, pr1, 1, P(cc, TCS_ANY), 0,
                                                binder_mut, -1, NULL);
    cc->when_pending = 1;
    tc_sem *lt = type_of(cc, e->b);
    cc->when_pending = 0; cc->lam_expected = NULL;
    tc_sem *res = lt && lt->kind == TCS_FUNCTION ? lt->elem : NULL;
    if (e->mode && res && !sem_sendable(res) && e->b->a && when_result_fresh(e->b->a)) e->detached = 1;
    else if (e->mode && res && res->kind != TCS_ERROR && !sem_sendable(res))
        diag(cc, e, TC_RULE_SHARED_INVALID_RESULT, "a 'when' expression may only return numbers, strings, handles or a fresh array or struct "
             "of basic values, not an object of the shared structure");
    /* The result comes back through the VM (ASK_TOKEN / ASK_REPLY / ASK_WAIT, tc_cg_fn.c): the body is
     * posted as a void lambda that ends in the reply (mode 7 marks it). A string or a handle crosses
     * the way a channel send carries it: exported by the owner, a foreign reference for the asker. */
    int vm_reply = e->mode && res && res->kind != TCS_VOID && res->kind != TCS_ERROR;
    if (e->b->mode == 7 && e->rmethod) { vm_reply = 1; res = (tc_sem *)e->rmethod; }   /* a re-walk: the body's sem
                                                                                        * was overridden below */
    int void_body = e->mode && res && res->kind == TCS_VOID && !vm_reply;             /* `=> f(xs)` with f void: posted */
    if (vm_reply) {
        e->b->mode = 7;
        e->rmethod = res;                                   /* the result the re-walk cannot see any more */
        e->b->sem = tc_sem_function_rebuild(cc->sem, lt, pr1, P(cc, TCS_VOID), 0);
    } else if (!e->mode || void_body) e->b->mode = 8;      /* a statement body: codegen may build it as an image */
    /* every body goes straight onto the mailbox, `h.mb.send(body)` */
    tc_expr *tgt = (tc_expr *)tc_arena_alloc(cc->scratch, sizeof(tc_expr)); memset(tgt, 0, sizeof(*tgt));
    tgt->kind = TC_E_MEMBER; tgt->line = e->line; tgt->col = e->col; tgt->a = e->a;
    tgt->name = "mb"; tgt->namelen = 2;
    tgt->mode = 1;                                          /* the handle's local mailbox: only this lowering reaches it */
    tc_expr *mem = (tc_expr *)tc_arena_alloc(cc->scratch, sizeof(tc_expr)); memset(mem, 0, sizeof(*mem));
    mem->kind = TC_E_MEMBER; mem->line = e->line; mem->col = e->col; mem->a = tgt;
    mem->name = "send"; mem->namelen = 4;
    mem->mode = 1;                                          /* the `when` post: never waits (TCE34014 skips it) */
    tc_expr *call = (tc_expr *)tc_arena_alloc(cc->scratch, sizeof(tc_expr)); memset(call, 0, sizeof(*call));
    call->kind = TC_E_CALL; call->line = e->line; call->col = e->col; call->a = mem;
    call->list = (tc_expr **)tc_arena_alloc(cc->scratch, sizeof(tc_expr *)); call->list[0] = e->b; call->nlist = 1;
    e->c = call;
    type_of(cc, call);
    r = e->mode ? (vm_reply ? res : (void_body ? P(cc, TCS_VOID) : P(cc, TCS_ERROR))) : P(cc, TCS_VOID);
    return r;
}

tc_sem *type_of(tc_check *cc, tc_expr *e) {
    if (!e) return P(cc, TCS_ERROR);
    if (e->sem) return (tc_sem *)e->sem;
    for (int i = 0; i < tl_ninprog; i++) if (tl_inprog[i] == e) return P(cc, TCS_ERROR);
    if (tl_ninprog < 128) tl_inprog[tl_ninprog++] = e;
    int nnew = e->kind == TC_E_NEW && e->type ? e->type->ngargs : 0;
    for (int i = 0; i < e->ntlist + nnew; i++) {
        tc_type *ta = i < e->ntlist ? e->tlist[i] : e->type->gargs[i - e->ntlist];
        if (names_tuple(cc, ta))
            diag_at(cc, ta->line, ta->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not a type argument");
        check_type_ann(cc, ta);
    }

    if (e->const_mark) diag(cc, e, TC_RULE_SYNTAX_INVALID_SOURCE, "'const' does not start an expression");
    if (e->brace_start) diag(cc, e, TC_RULE_EXPR_BRACE_AFTER_ARROW, "a value here may not start with '{': parenthesize a struct literal or use 'do { ... }'");
    tc_sem *r = P(cc, TCS_ERROR);
    if (cc->await_all_seen && e->a && e->a->kind == TC_E_IDENT &&
        (e->kind == TC_E_INDEX || (e->kind == TC_E_MEMBER && name_eq(e->name, e->namelen, "length", 6)))) cc->element_base = e->a;
    if (cc->await_all_seen && e->kind == TC_E_ASSIGN && e->a && e->a->kind == TC_E_INDEX) cc->element_base = e->a->a;
    if (e->kind == TC_E_IF || e->kind == TC_E_MATCH || e->kind == TC_E_SELECT || e->kind == TC_E_LETIN || e->kind == TC_E_DO ||
        e->kind == TC_E_ARRAY || e->kind == TC_E_STRUCT)
        fn_value_context(cc, e, cc->expect_node == (const void *)e ? (tc_sem *)cc->expect_type
                              : cc->fnval_node == (const void *)e ? (tc_sem *)cc->fnval_expected : NULL);
    switch (e->kind) {
        /* `42u32` lexed as `42u` plus a stray `32`, and a bare `32` is a legal expression
         * statement whose value is discarded — so it compiled and meant something else. The
         * lexer now swallows the whole run and marks it; this is where it is reported. */
        case TC_E_INT:         check_number_token(cc, e, "the only integer suffixes are 'u' (uint) and 'i' (int)");
                               check_int_literal(cc, e);
                               r = P(cc, e->tok.num_suffix == 'u' ? TCS_UINT : TCS_INT); break;
        case TC_E_FLOAT:       check_number_token(cc, e, "the float suffix is 'f' (f32); no suffix means f64");
                               r = P(cc, TCS_F32); break;
        case TC_E_DOUBLE:      check_number_token(cc, e, "the float suffix is 'f' (f32); no suffix means f64");
                               r = P(cc, TCS_F64); break;
        case TC_E_STR:         r = P(cc, TCS_STRING); break;
        case TC_E_BINSTR:      r = tc_sem_array(cc->sem, P(cc, TCS_BYTE)); break;
        case TC_E_BOOL:        r = P(cc, TCS_BOOL); break;
        case TC_E_NULL:        r = P(cc, TCS_NULL); break;
        case TC_E_UNREACHABLE: r = P(cc, TCS_NEVER); break;
        case TC_E_THROW: r = type_of_throw(cc, e); break;
        case TC_E_WILDCARD:    r = P(cc, TCS_ANY); break;
        case TC_E_ERROR:       r = P(cc, TCS_ERROR); break;
        case TC_E_THIS: r = type_of_this(cc, e); break;
        case TC_E_IDENT: r = type_of_ident(cc, e); break;
        case TC_E_UNARY: r = type_of_unary(cc, e); step_index_store(cc, e, r); break;
        case TC_E_DENULL: r = type_of_denull(cc, e); break;
        case TC_E_POSTOP: r = type_of_postop(cc, e); step_index_store(cc, e, r); break;
        case TC_E_BINARY: r = type_of_binary(cc, e); break;
        case TC_E_ASSIGN: r = type_of_assign(cc, e); break;
        case TC_E_CAST: case TC_E_IS:
            if (names_tuple(cc, e->type))
                diag_at(cc, e->type->line, e->type->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not the type of a cast or of 'is'");
            r = e->kind == TC_E_CAST ? type_of_cast(cc, e) : type_of_is(cc, e);
            break;
        case TC_E_TUPLE: r = type_of_tuple(cc, e); break;
        case TC_E_STRUCT: r = type_of_struct(cc, e); break;
        case TC_E_ARRAY: r = type_of_array(cc, e); break;
        case TC_E_INDEX: r = type_of_index(cc, e); break;
        case TC_E_MEMBER: r = type_of_member(cc, e); break;
        case TC_E_NEW: {
            int before = cc->errors;
            r = type_of_new(cc, e);
            if (cc->errors == before && !(r->kind == TCS_ARRAY && r->elem->kind == TCS_VOID)) void_arguments(cc, e);
            break;
        }
        case TC_E_SPAWN: r = type_of_spawn(cc, e); break;
        case TC_E_WITH: r = type_of_with(cc, e); break;
        case TC_E_WHEN: r = type_of_when(cc, e); break;
        case TC_E_CHANNEL: r = type_of_channel(cc, e); break;
        case TC_E_COROUTINE: r = type_of_coroutine(cc, e); break;
        case TC_E_YIELD: r = type_of_yield(cc, e); break;
        case TC_E_DO: r = type_of_do(cc, e); break;
        case TC_E_LAMBDA: r = type_of_lambda(cc, e); break;
        case TC_E_LETIN: r = type_of_letin(cc, e); break;
        case TC_E_IF: r = type_of_if(cc, e); break;
        case TC_E_MATCH: r = type_of_match(cc, e); break;
        case TC_E_SELECT: r = type_of_select(cc, e); break;
        case TC_E_CALL: r = type_of_call(cc, e); break;
        default: r = P(cc, TCS_ANY); break;
    }

    if (tl_ninprog > 0) tl_ninprog--;
    if (e->kind == TC_E_INDEX && (const void *)e != cc->assign_target) unchecked_element(cc, e->a, e);
    if (r->kind == TCS_VOID && (const void *)e != cc->assign_target && void_read(e))
        diag(cc, e, TC_RULE_EXPR_VOID_VALUE, "'void' has no value - %s", e->kind == TC_E_INDEX ? "a 'void[]' has no element to read" : "it cannot be read");
    if (e->ntlist > 0 && r->kind != TCS_ERROR &&      /* spec 2.5.5: a value that is not a generic function takes no type arguments */
        ((e->kind != TC_E_IDENT && e->kind != TC_E_MEMBER && e->kind != TC_E_CALL && e->kind != TC_E_NEW) ||
         (e->kind == TC_E_MEMBER && !e->is_callee && !e->rfn && !e->rmethod && !e->rextern && !e->enum_case && e->a && receiver_is_value(cc, e->a))))
        diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "this value is not a generic function: it takes no type arguments");
    if (e->kind == TC_E_CALL || e->kind == TC_E_INDEX || e->kind == TC_E_BINARY || e->kind == TC_E_UNARY || e->kind == TC_E_POSTOP)
        const_receiver_call(cc, e, &r);
    e->sem = r;
    if (tl_provisional) prov_stamped(e);            /* provisional spine: unstamped again for the re-walk */
    if (tl_trial) tc_trial_stamped(e);
    return r;
}

tc_sem *tc_type_of(tc_check *cc, tc_expr *e) { return type_of(cc, e); }
