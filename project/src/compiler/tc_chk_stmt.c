/**
 * tc_chk_stmt.c - The statement walk of a body: `check_block` / `check_stmt` and one `check_s_<kind>` per statement
 * form, the scope discipline inside a body, `let` binding, the function / method body entry points with
 * their `this` / `Self` / parameter setup, and the syntactic statement-SHAPE queries the rest of
 * the checker asks (does it return, does it break).
 */
#include "tc_chk.h"

/* forward declarations (module-local) */
static void check_stmt(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret);
static void check_params(tc_check *cc, tc_param *params, int n, tc_scope *fs, tc_scope *parent, tc_decl *clsdecl,
                         uint32_t line, uint32_t col, int value_last);
static int stmt_leaves_body(tc_check *cc, tc_stmt *s, int in_do);

/* Does this statement contain a `return` on any path? */
int stmt_has_return(tc_stmt *s) {
    if (!s) return 0;
    if (s->kind == TC_S_RETURN) return 1;
    for (int i = 0; i < s->nstmts; i++) if (stmt_has_return(s->stmts[i])) return 1;
    if (stmt_has_return(s->then_s) || stmt_has_return(s->else_s) || stmt_has_return(s->init)) return 1;
    for (int i = 0; i < s->nscases; i++) if (stmt_has_return(s->scases[i].body_block)) return 1;
    return 0;
}

/* Does every `return` in a do-block's immediate structure adapt to the target type `to`? (so a
 * literal `return 0` in a `do {…}` assigned to `uint` adapts, instead of a spurious TCE30001). */
int do_returns_adapt(tc_check *cc, tc_stmt *s, tc_sem *to) {
    if (!s) return 1;
    if (s->kind == TC_S_RETURN) return !s->expr || assignable_ctx(cc, s->expr, type_of(cc, s->expr), to);
    for (int i = 0; i < s->nstmts; i++) if (!do_returns_adapt(cc, s->stmts[i], to)) return 0;
    if (!do_returns_adapt(cc, s->then_s, to) || !do_returns_adapt(cc, s->else_s, to) || !do_returns_adapt(cc, s->init, to)) return 0;
    for (int i = 0; i < s->nscases; i++) if (!do_returns_adapt(cc, s->scases[i].body_block, to)) return 0;
    return 1;
}

/* A `return (a, b)` (tuple) anywhere in the immediate block structure (for TCE05022 in do-exprs). */
int stmt_has_tuple_return(tc_stmt *s) {
    if (!s) return 0;
    if (s->kind == TC_S_RETURN && s->expr && s->expr->kind == TC_E_TUPLE) return 1;
    for (int i = 0; i < s->nstmts; i++) if (stmt_has_tuple_return(s->stmts[i])) return 1;
    if (stmt_has_tuple_return(s->then_s) || stmt_has_tuple_return(s->else_s) || stmt_has_tuple_return(s->init)) return 1;
    for (int i = 0; i < s->nscases; i++) if (stmt_has_tuple_return(s->scases[i].body_block)) return 1;
    return 0;
}

/* Does a block being checked declare `name`, a local variable or a nested function, further on? */
int declared_later(const tc_check *cc, const char *name, int len) {
    for (const tc_block_frame *f = cc->blocks; f; f = f->outer)
        for (int i = 0; i < f->block->nstmts; i++) {
            const tc_stmt *st = f->block->stmts[i];
            if (st->kind == TC_S_FNDECL && st->fndecl && name_eq(st->fndecl->name, st->fndecl->namelen, name, len)) return 1;
            if (st->kind != TC_S_LET) continue;
            for (int v = 0; v < st->nvars; v++) {
                const tc_vardecl *var = &st->vars[v];
                if (var->name && name_eq(var->name, var->namelen, name, len)) return 1;
                for (int k = 0; k < var->ndelems; k++)
                    if (var->delems[k] && name_eq(var->delems[k], var->delemlens[k], name, len)) return 1;
            }
        }
    return 0;
}

/* Does statement `st` declare `name`: a `let` binding it or a nested function of that name? */
static int stmt_declares(const tc_stmt *st, const char *name, int len) {
    if (st->kind == TC_S_FNDECL) return st->fndecl && name_eq(st->fndecl->name, st->fndecl->namelen, name, len);
    if (st->kind != TC_S_LET) return 0;
    for (int v = 0; v < st->nvars; v++) {
        const tc_vardecl *var = &st->vars[v];
        if (var->name && name_eq(var->name, var->namelen, name, len)) return 1;
        for (int k = 0; k < var->ndelems; k++)
            if (var->delems[k] && name_eq(var->delems[k], var->delemlens[k], name, len)) return 1;
    }
    return 0;
}

int declared_later_than(const tc_check *cc, const tc_sym *s, const char *name, int len) {
    if (!cc->blocks) return 0;
    for (tc_scope *q = cc->scope; q && q != cc->blocks->scope; q = q->parent)   /* pattern, loop and lambda bindings inside the innermost block */
        if (tc_scope_lookup_local(q, name, len) == s) return 0;
    for (const tc_block_frame *f = cc->blocks; f; f = f->outer) {
        if (tc_scope_lookup_local(f->scope, name, len) == s) return 0;   /* bound in this block already */
        for (int i = f->at; i < f->block->nstmts; i++)
            if (stmt_declares(f->block->stmts[i], name, len)) return i == f->at ? 2 : 1;
        tc_scope *stop = f->outer ? f->outer->scope : NULL;
        for (tc_scope *q = f->scope->parent; q && q != stop; q = q->parent)   /* parameters, pattern and loop bindings between two blocks */
            if (tc_scope_lookup_local(q, name, len) == s) return 0;
    }
    return 0;
}

void check_block_in(tc_check *cc, tc_stmt *blk, tc_scope *sc, tc_sem *ret) {
    if (!blk) return;
    tc_scope *parent = cc->scope;
    cc->scope = sc;
    tc_block_frame frame = { blk, cc->blocks, 0, sc };
    cc->blocks = &frame;
    int saved_dead = cc->in_dead_code;
    for (int i = 0; i < blk->nstmts; i++) {
        tc_stmt *st = blk->stmts[i];
        frame.at = i;
        if (!cc->in_dead_code && !flow_reachable(cc, st->flow)) {
            diag_at(cc, st->line, st->col, TC_RULE_FLOW_UNREACHABLE, "unreachable code");   /* one note per region */
            cc->in_dead_code = 1;
        }
        check_stmt(cc, st, sc, ret);
        cc->scope = sc;
    }
    cc->in_dead_code = saved_dead;
    cc->blocks = frame.outer;
    cc->scope = parent;
}

void check_block(tc_check *cc, tc_stmt *blk, tc_scope *parent, tc_sem *ret) {
    if (!blk) return;
    tc_scope *sc = tc_scope_new(cc->scratch, parent);
    cc->scope = parent;
    check_block_in(cc, blk, sc, ret);
}

/* Every rule that relates a `let` variable to its INITIALIZER, before the name is bound: TCE04005 (missing
 * initializer), string-enum literal membership, a self-referential init, TCE05020
 * (a tuple outside return/unpacking), the
 * assignability of the initializer to the annotation, and TCE30001 (a lambda's `mut` params).
 * Hands back the two types the binding needs: the ANNOTATION (*vtp, NULL if none) and the INITIALIZER's
 * inferred type (*itp, NULL if there is no initializer). */
static void check_let_init(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_vardecl *v, tc_sem **vtp, tc_sem **itp) {
    if (!v->init && v->name && v->dkind == 0)   /* TCE04005: must be initialized */
        diag_at(cc, s->line, s->col, TC_RULE_VARIABLE_MISSING_INITIALIZER, "variable '%.*s' must have an initializer", v->namelen, v->name);
    tc_sem *vt = v->type ? tc_lower_type_scoped(cc->sem, sc, v->type) : NULL;
    if (vt && v->is_const) vt = tc_sem_const(cc->sem, vt);
    if (v->type) { check_type_ann(cc, v->type);             /* TCE03005/142: bad type-name reference */
                   if (!cc->this_type) check_self_misuse(cc, v->type);
                   if (!v->dkind && names_tuple(cc, v->type))
                       diag_at(cc, v->type->line, v->type->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not a variable type"); }   /* TCE03008: `Self` outside a class */
    /* `let x = x + 1`, `let f = fn() = f()`: the name is not bound until the initializer is done, so a use
     * inside it is an unknown identifier — type_of_ident names the cause from this stack. */
    int pushed = 0;
    if (v->init && cc->ninitializing < 16) {
        cc->initializing[cc->ninitializing] = v;
        cc->initializing_lambda[cc->ninitializing++] = cc->lambda_depth;
        pushed = 1;
    }
    if (vt && vt->kind == TCS_FUNCTION && v->init && v->init->kind == TC_E_LAMBDA) cc->lam_expected = vt;
    if (vt && v->init && joins_branches(v->init)) cc->join_expected = vt;
    cc->expect_node = v->init; cc->expect_type = vt;
    tc_sem *it = v->init ? type_of(cc, v->init) : NULL;
    cc->join_expected = NULL;
    if (pushed) cc->ninitializing--;
    if (it && it->kind == TCS_TUPLE && v->dkind == 0 && v->init && v->init->kind != TC_E_YIELD &&   /* TCE05020: tuples are returns+unpacking ONLY */
        !(v->init->kind == TC_E_CHANNEL && v->init->mode == 2))                                   /* an inbox has its own rule */
        diag(cc, v->init, tuple_value_rule(v->init), v->init->kind == TC_E_TUPLE
             ? "a tuple value stands only where it is the function's result, not bound to one variable"
             : "a tuple must be destructured ('let (a, b) = ...'), not bound to one variable");
    if (!v->type && v->init && v->init->kind == TC_E_LAMBDA)
        for (int i = 0; i < v->init->nparams; i++)
            if (!v->init->params[i].type)
                diag(cc, v->init, TC_RULE_FUNCTION_UNTYPED_PARAMETER, "parameter '%.*s' has no type and nothing gives it one: write its type",
                     v->init->params[i].namelen, v->init->params[i].name ? v->init->params[i].name : "");
    if (v->is_nullable && it)                          /* `let x? = e` wraps the inferred type to T? */
        it = tc_sem_nullable(cc->sem, it);
    if (!v->type && is_empty_array_literal(v->init)) {
        diag(cc, v->init, TC_RULE_LITERAL_UNTYPED_EMPTY_ARRAY, "an empty array literal needs a type context (annotate or cast)");
        it = P(cc, TCS_ERROR);                              /* spec 3.4.4: no element type, and no `never[]` either */
    } else if (!v->type && untyped_empty_use(cc, v->init))  /* joined values that are all `[]` */
        it = P(cc, TCS_ERROR);
    if (vt && it && v->dkind != '(' && !assignable_ctx(cc, v->init, it, vt)) {
        tc_rule fit = fit_code(cc, v->init, it, vt, TC_RULE_TYPE_MISMATCH);
        diag_general(cc, v->init->line, v->init->col, fit, "initializer does not satisfy the declared type");
        diag_missing_fields_too(cc, v->init, vt, fit);
        diag_explain(cc, it, vt);
    }
    *vtp = vt; *itp = it;
}

/* The type each name of a DESTRUCTURING declaration takes from `it`, into `out`: TCE02001 for a
 * repeated name in one pattern (`_` may repeat), then the type the pattern gives each name.
 * Shared by local and global declarations. */
void pattern_elem_types(tc_check *cc, uint32_t line, uint32_t col, tc_vardecl *v, tc_sem *it, tc_sem **out) {
    /* `_` is the discard placeholder, not a binding, so it may repeat; the
     * reference exempts it too. */
    for (int k = 0; k < v->ndelems; k++)           /* TCE02001: `[dup, dup]` in one pattern */
        for (int q = 0; q < k; q++)
            if (v->delems[k] && v->delems[q] &&
                !(v->delemlens[k] == 1 && v->delems[k][0] == '_') &&
                name_eq(v->delems[k], v->delemlens[k], v->delems[q], v->delemlens[q]))
                { diag_at(cc, line, col, TC_RULE_DECL_DUPLICATE_NAME, "duplicate binding '%.*s' in destructuring pattern", v->delemlens[k], v->delems[k]); break; }
    if (v->dbadspread)
        diag_at(cc, line, col, TC_RULE_DESTRUCTURE_MISPLACED_SPREAD, "a spread in a destructuring comes last, and once");
    if (it && it->kind == TCS_NAMED) {
        tc_sem *bound = generic_constraint(cc, it);
        if (bound && (bound->kind == TCS_STRUCT || bound->kind == TCS_ARRAY || sem_is_value_struct(bound))) it = bound;
    }
    tc_sem *itb = it ? (it->kind == TCS_NULLABLE ? it->elem : it) : NULL;
    int bad_kind = 0;
    if (it && it->kind != TCS_ANY && it->kind != TCS_ERROR && it->kind != TCS_NAMED && it->kind != TCS_NEVER) {
        int fits = v->dkind == '[' ? itb->kind == TCS_ARRAY
                 : v->dkind == '{' ? itb->kind == TCS_STRUCT || sem_is_value_struct(itb)
                 : itb->kind == TCS_TUPLE;
        if (!fits || it->kind == TCS_NULLABLE) {
            char got[96];
            tc_sem_to_string(it, got, sizeof got);
            bad_kind = 1;
            diag_at(cc, line, col, TC_RULE_DESTRUCTURE_WRONG_KIND, "this destructuring takes %s, got '%s'",
                    v->dkind == '[' ? "an array" : v->dkind == '{' ? "a struct" : "a call that returns a tuple", got);
        }
    }
    if (v->dkind == '(' && v->init && v->init->kind == TC_E_TUPLE)
        diag(cc, v->init, TC_RULE_TUPLE_MISPLACED_VALUE, "a tuple value stands only where it is the function's result: destructure a call that returns it");
    if (itb && v->dkind == '{' && v->drest >= 0 && itb->kind == TCS_NOMINAL && sem_is_value_struct(itb)) {
        tc_sem *fields = tc_lower_struct_instance(cc->sem, itb);
        if (fields) itb = fields;
    }
    for (int k = 0; k < v->ndelems; k++) {
        tc_sem *dt = P(cc, TCS_ANY);                  /* element type from the init's shape */
        /* the source field for `{field: bind}` is dfields (= delems when not renamed) */
        const char *fld = v->dfields ? v->dfields[k] : v->delems[k];
        int fldlen = v->dfields ? v->dfieldlens[k] : v->delemlens[k];
        if (itb && v->dkind == '(' && itb->kind == TCS_TUPLE && k < itb->nmembers) dt = itb->members[k];
        if (itb && v->dkind == '(' && itb->kind == TCS_TUPLE && k == 0 &&
            v->ndelems != itb->nmembers)          /* TCE05019: `(a)`/`(a,b,c)` vs a pair */
            diag_at(cc, line, col, TC_RULE_TUPLE_ARITY, "tuple destructuring expects %d name(s), got %d",
                    itb->nmembers, v->ndelems);
        else if (itb && v->dkind == '[' && itb->kind == TCS_ARRAY) dt = (v->drest == k) ? itb : itb->elem;   /* `...rest` is the tail array, not one element */
        else if (itb && v->dkind == '{' && itb->kind == TCS_STRUCT) {
            if (v->drest == k) {                      /* `...rest` collects the fields not bound above */
                size_t cap = (size_t)(itb->nmembers > 0 ? itb->nmembers : 1);
                const char **fn = malloc(sizeof(*fn) * cap); int *fl = malloc(sizeof(*fl) * cap); tc_sem **ty = malloc(sizeof(*ty) * cap);
                if (!fn || !fl || !ty) abort();
                int rn = 0;
                for (int j = 0; j < itb->nmembers; j++) {
                    int taken = 0;
                    for (int o = 0; o < v->ndelems; o++) {
                        if (o == k) continue;
                        const char *of = v->dfields ? v->dfields[o] : v->delems[o];
                        int ofl = v->dfields ? v->dfieldlens[o] : v->delemlens[o];
                        if (itb->fnamelens[j] == ofl && memcmp(itb->fnames[j], of, (size_t)ofl) == 0) { taken = 1; break; }
                    }
                    if (!taken) { fn[rn] = itb->fnames[j]; fl[rn] = itb->fnamelens[j]; ty[rn] = itb->members[j]; rn++; }
                }
                dt = tc_sem_struct(cc->sem, fn, fl, ty, rn);
                free(fn); free(fl); free(ty);
            } else {
                int found = 0;
                for (int j = 0; j < itb->nmembers && !found; j++)
                    if (itb->fnamelens[j] == fldlen && memcmp(itb->fnames[j], fld, (size_t)fldlen) == 0) { dt = itb->members[j]; found = 1; }
                if (!found && !bad_kind) diag_at(cc, line, col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", fldlen, fld);
            }
        }
        else if (itb && v->dkind == '{' && itb->kind == TCS_NOMINAL && v->drest != k && sem_is_value_struct(itb)) {
            tc_sem *ft = member_type(cc, NULL, itb, fld, fldlen);   /* a generic struct: its fields, instantiated */
            if (ft && ft->kind != TCS_ERROR) dt = ft;
            else if (!bad_kind) diag_at(cc, line, col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", fldlen, fld);
        }
        if (v->dkind != '(' && dt->kind == TCS_VOID)
            diag_at(cc, line, col, TC_RULE_EXPR_VOID_VALUE, "'void' has no value - it cannot be read");
        dt = read_through(cc, it, dt);
        if (v->is_const) dt = tc_sem_const(cc->sem, dt);
        if (v->dnull && v->dnull[k]) dt = tc_sem_nullable(cc->sem, dt);   /* `bind?` → nullable */
        out[k] = dt;
    }
}

/* Bind the names of a DESTRUCTURING `let` — `let (a, b) = …`, `let [a, ...rest] = …`, `let {x, y} = …`. */
static void bind_let_pattern(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_vardecl *v, tc_sem *bind, tc_sem *it) {
    (void)bind;
    tc_sem **types = tc_arena_alloc(cc->scratch, sizeof *types * (size_t)(v->ndelems + 1));
    pattern_elem_types(cc, s->line, s->col, v, it, types);
    for (int k = 0; k < v->ndelems; k++) {
        tc_sym *y = tc_scope_add(sc, TC_SYM_VAR, v->delems[k], v->delemlens[k], NULL);
        y->type = types[k]; y->fixed = v->is_const; y->flow_origin = &v->delems[k];
        record_type(cc, v->delems[k], v->delemlens[k], v->delemlines ? v->delemlines[k] : s->line, types[k]);
    }
}

/* Bind the single name of a plain `let x = …`: TCE02001 for a redeclaration in the same scope, the symbol
 * itself (type, const-ness, effectively-const), and the recorded type + display for `@Type`. */
static void bind_let_name(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_vardecl *v, tc_sem *bind, tc_sem *it) {
    tc_sym *prior = tc_scope_lookup_local(sc, v->name, v->namelen);   /* re-declared in the same scope: a local, a parameter or a nested fn */
    if (prior && (prior->kind == TC_SYM_VAR || prior->kind == TC_SYM_PARAM || prior->kind == TC_SYM_FN))
        diag_at(cc, s->line, s->col, TC_RULE_DECL_DUPLICATE_NAME, "duplicate variable '%.*s'", v->namelen, v->name);
    tc_sym *y = tc_scope_add(sc, TC_SYM_VAR, v->name, v->namelen, NULL);
    y->flow_origin = v;
    y->type = bind; y->fixed = v->is_const;
    int effc = v->is_const ||                     /* effectively-const: never an assignment target */
               (cc->census_valid && !census_assigned(cc, v->name, v->namelen));
    if (effc && v->init && v->init->kind == TC_E_COROUTINE) y->coro_fn = v->init->a;
    { int t2, dp2 = 0; if (effc && v->init && cond_static_truth(cc, v->init, &t2, &dp2))
          y->const_truthy = t2 ? 1 : 2; }         /* propagates into TCW09801 (initializer analysis) */
    if (effc && v->init && v->init->kind == TC_E_CALL &&   /* `= V.Ctor(…)` on an (effectively-)const:
                                                   * no reassignment ⇒ the tag is static */
        v->init->a && v->init->a->kind == TC_E_MEMBER && v->init->a->a &&
        v->init->a->a->kind == TC_E_IDENT) {
        tc_sem *bs = bind && bind->kind == TCS_NULLABLE ? bind->elem : bind;
        tc_decl *bd = bs && bs->kind == TCS_NOMINAL && !sem_is_builtin_decl(bs->decl) ? (tc_decl *)bs->decl : NULL;
        if (bd && bd->kind == TC_D_TYPE && bd->aliased && bd->aliased->kind == TC_T_VARIANT) {
            /* only a REAL `V.Ctor(…)` construction: the base must resolve to the
             * variant TYPE and the member must be one of its ctors — a Result-returning
             * `ns.fn(…)` call has the same AST shape (FP: stamped ctor "listDir") */
            tc_sym *bsym = cc->scope ? tc_scope_lookup(cc->scope, v->init->a->a->name, v->init->a->a->namelen) : NULL;
            int is_ctor = 0;
            for (int ci2 = 0; ci2 < bd->aliased->nctors; ci2++)
                if (name_eq(bd->aliased->ctors[ci2].name, bd->aliased->ctors[ci2].namelen,
                            v->init->a->name, v->init->a->namelen)) { is_ctor = 1; break; }
            if (is_ctor && bsym && bsym->kind == TC_SYM_TYPE && (tc_decl *)bsym->decl == bd)
                { y->const_ctor = v->init->a->name; y->const_ctorlen = v->init->a->namelen; }
        }
    }
    /* `let r = x as?/as! V.Ctor` no longer stamps the binding: the ctor is
     * an ASSIGNMENT fact on the flow graph (see cl_assign), so it is
     * derived at each use and correctly dropped by a later write. */
    tc_typerec *rr = record_type(cc, v->name, v->namelen, s->line, bind);
    if (rr && !v->type) {                /* a constructor type prints itself (tc_sem_to_string);
                                          * only these two still need reconstruction */
        if (v->init && v->init->kind == TC_E_COROUTINE) {   /* coro(name: T, …) -> R with param names */
            const char *cd = build_coroutine_display(cc, v->init);
            if (cd) rr->display = cd;
        }
        else { const char *gf = generic_fn_inst_display(cc, v->init);   /* `isType<{x:uint}>` → fn(x: string) -> x is { x: uint } */
               if (gf) rr->display = gf; }
    }
}

/* `TC_S_LET` */
void check_s_let(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    for (int i = 1; i < s->nvars; i++)
        if (!s->vars[i].is_const != !s->vars[0].is_const) {
            diag_at(cc, s->line, s->col, TC_RULE_VARIABLE_MIXED_CONST, "either every name in a declaration is const or none is");
            break;
        }
    for (int i = 0; i < s->nvars; i++) {
        tc_vardecl *v = &s->vars[i];
        tc_sem *vt, *it;
        if (v->init && v->dkind == '(') cc->inbox_ctor_ok = cc->destructured = v->init;   /* `let (tx, rx) = inbox<T>(cap)` */
        else if (v->init && !v->dkind) tc_mark_inbox_use(v->init, 2);           /* rebound: it moves */
        check_let_init(cc, s, sc, v, &vt, &it);
        /* An ANNOTATED let is already caught by assignability (TCE30001); this is the bare
         * `let x = voidCall()`, where the binding simply took void as its type. */
        if (!vt && v->init && !cc->concrete_instance && void_not_a_value(cc, v->init, it, "it cannot be bound to a name"))
            it = P(cc, TCS_ERROR);
        tc_sem *bind = vt ? vt : (it ? it : P(cc, TCS_ANY));
        if (v->is_const) bind = tc_sem_const(cc->sem, bind);
        if (v->dkind == '(' && v->type)
            diag_at(cc, s->line, s->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple destructuring does not accept a type annotation");
        if (v->dkind) {
            bind_let_pattern(cc, s, sc, v, bind, it);
            if (v->dkind == '(' && v->ndelems == 2 && v->delems[0] && result_op_call(v->init)) {
                tc_sym *y = tc_scope_lookup_local(sc, v->delems[0], v->delemlens[0]);
                if (y) y->result_op = v->init;
            }
            if (v->dkind == '(' && v->ndelems == 2 && v->delems[0] && v->delems[1] && await_all_call(v->init)) {
                tc_sym *y = tc_scope_lookup_local(sc, v->delems[0], v->delemlens[0]), *z = tc_scope_lookup_local(sc, v->delems[1], v->delemlens[1]);
                if (y && z) { y->await_all = z->await_all = v; cc->await_all_seen = 1; }
            }
        } else if (v->name) {
            bind_let_name(cc, s, sc, v, bind, it);
            tc_sym *y = v->is_const ? tc_scope_lookup_local(sc, v->name, v->namelen) : NULL;
            if (y && y->flow_origin == v)
                y->unbound_type = v->type ? tc_lower_type_scoped(cc->sem, sc, v->type) : it;
        }
    }
}

/* Does a `return` here belong to a message builder? */
static int in_builder_body(tc_check *cc) {
    for (tc_scope *q = cc->scope; q; q = q->parent) {
        if (q->arena_body) return 1;
        if (q->fn_boundary) return 0;
    }
    return 0;
}

/* `TC_S_RETURN` */
static void check_s_return(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    if (ret && ret->kind == TCS_NEVER) {
        diag_at(cc, s->line, s->col, TC_RULE_FUNCTION_NEVER_RETURNS, "a function that returns 'never' cannot return");
        if (s->expr) type_of(cc, s->expr);
        return;
    }
    if (!s->expr && ret && ret->kind != TCS_VOID && ret->kind != TCS_ANY && ret->kind != TCS_ERROR)
        diag_at(cc, s->line, s->col, in_builder_body(cc) ? TC_RULE_FUNCTION_MISSING_RETURN_VALUE : TC_RULE_FUNCTION_MISSING_RETURN_VALUE, "bare 'return' in a function that returns a value");
    tc_mark_inbox_use(s->expr, 2);                       /* returned: it moves out */
    if (s->expr && s->expr->kind == TC_E_LAMBDA && ret && ret->kind == TCS_FUNCTION) cc->lam_expected = ret;
    if (s->expr && ret && ret->kind != TCS_ANY && joins_branches(s->expr)) cc->join_expected = ret;
    if (ret) { cc->expect_node = s->expr; cc->expect_type = ret; }
    if (s->expr && (!cc->in_do || cc->do_tail)) cc->tail_node = s->expr;
    tc_sem *t = s->expr ? type_of(cc, s->expr) : P(cc, TCS_VOID);
    cc->join_expected = NULL;
    if (s->expr && t->kind == TCS_TUPLE && cc->in_do && !cc->do_tail)
        diag(cc, s->expr, TC_RULE_TUPLE_MISPLACED_VALUE, "a tuple leaves a do-expression only where the do-expression is the function's result");
    if (s->expr && ret && ret->kind != TCS_ANY && !assignable_ctx(cc, s->expr, t, ret)) {
        diag(cc, s->expr, in_builder_body(cc) ? TC_RULE_TYPE_MISMATCH : fit_code(cc, s->expr, t, ret, TC_RULE_TYPE_MISMATCH), "returned value not assignable to the return type");
        diag_explain(cc, t, ret);
    } else if (s->expr && ret && names_scope_param(cc, ret, 0) && !strict_generic_ret(cc, s->expr, t, ret)) {   /* `-> T` returns a T for every instantiation */
        diag(cc, s->expr, TC_RULE_TYPE_MISMATCH, "returned value is not the result type for every instantiation of the type parameter it names");
        diag_explain(cc, t, ret);
    }
    if (cc->collecting && flow_reachable(cc, s->flow)) {
        if (cc->in_do && ret && t->kind != TCS_NEVER) t = ret;
        int lit = is_int_literal(s->expr) || is_float_literal(s->expr);
        tc_sem *acc = cc->collected ? cc->collected->type : NULL;
        if (acc && t->kind == TCS_ERROR) return;             /* spec 2.5.1: an error reported elsewhere takes no part */
        if (acc && acc->kind == TCS_ERROR && untyped_empty(s->expr)) return;   /* nor does `[]` give a type the others did not */
        if (!acc || acc->kind == TCS_ERROR) {
            if (!cc->collected) cc->collected = tc_arena_alloc(cc->scratch, sizeof(*cc->collected));
            *cc->collected = (tc_inferred_result){.type = t};
            cc->collected_lit = lit ? s->expr : NULL;
            cc->collected_empty = untyped_empty(s->expr) ? s->expr : NULL;
            return;
        }
        tc_expr *ue = (tc_expr *)cc->collected_empty;
        tc_sem *j = join_untyped_empty(cc, &ue, acc, s->expr, t);
        cc->collected_empty = ue;
        if (!j) j = join_more_types(cc, acc, t, &cc->collected->unused, NULL);
        if (j->kind == TCS_ERROR) {
            tc_sem *ad = num_literal_join((tc_expr *)cc->collected_lit, acc, s->expr, t);
            if (ad) { j = ad; check_literal_range(cc, s->expr, ad->kind); }
        }
        if (j->kind == TCS_ERROR) { tc_sem *ci = join_nominals(cc, acc, t); if (ci) j = ci; }
        if (j->kind == TCS_ERROR && !join_unknown(cc, acc) && !join_unknown(cc, t)) {
            if (cc->in_do) cc->do_clash = 1;
            else diag_at(cc, s->line, s->col, TC_RULE_FUNCTION_NO_COMMON_RESULT_TYPE, "returned values have no common type - the result type cannot be inferred");
        }
        cc->collected->type = j;
        cc->collected_lit = (cc->collected_lit && lit) ? (is_float_literal((tc_expr *)cc->collected_lit) ? cc->collected_lit : s->expr) : NULL;
    }
}

/* `TC_S_BREAK, TC_S_CONTINUE` */
static void check_s_break(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    if (cc->loopdepth == 0 && cc->in_do)
        diag_at(cc, s->line, s->col, TC_RULE_DO_JUMP_OUT, "'%s' would leave a 'do' block", s->kind == TC_S_BREAK ? "break" : "continue");
    else if (cc->loopdepth == 0)
        diag_at(cc, s->line, s->col, s->kind == TC_S_BREAK ? TC_RULE_LOOP_BREAK_OUTSIDE : TC_RULE_LOOP_CONTINUE_OUTSIDE,
                "Control flow error: '%s' statement can only be used inside a loop",
                s->kind == TC_S_BREAK ? "break" : "continue");
}

/* `TC_S_IF` */
static void check_s_if(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    if (s->cond) cond_operand_ok(cc, s->cond, type_of(cc, s->cond), "a condition", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);
    flow_stamp_condition(cc, s->cond);
    { int ct, dp = 0; if (s->cond && cond_static_truth(cc, s->cond, &ct, &dp))   /* TCW09800 shallow / TCW09801 deep */
          diag(cc, s->cond, dp ? TC_RULE_EXPR_KNOWN_CONDITION : TC_RULE_EXPR_CONSTANT_CONDITION, "condition is always %s%s",
               ct ? "true" : "false", dp ? " (proven by initializer analysis)" : ""); }
    /* Nothing to bookkeep here any more, for either analysis.
     *
     * Narrowing: every use inside either branch derives its own type from the
     * flow graph, which already knows which side of the condition it is on. The
     * early-exit case (`if x == null { return }` ⇒ x is non-null for the rest of
     * the block) needs no work either — the diverging branch is pruned from the
     * join, so later uses sit on the condition's FALSE edge, and it stops at the
     * enclosing block for free because block structure IS flow structure
     * (was a leak past exactly that boundary). */
    check_stmt(cc, s->then_s, sc, ret);
    if (s->else_s) check_stmt(cc, s->else_s, sc, ret);
    cc->scope = sc;
}

/* Can a reachable part of `s` leave the body with a `return`, a throw or a `never` call?
 * Lambdas and nested functions have their own exits; a `do`'s `return` only ends the `do`. */
static int expr_leaves_body(tc_check *cc, tc_expr *e, int in_do) {
    if (!e || e->kind == TC_E_LAMBDA) return 0;
    if (e->kind == TC_E_THROW || e->kind == TC_E_UNREACHABLE) return 1;
    if (e->kind == TC_E_CALL && e->sem && ((tc_sem *)e->sem)->kind == TCS_NEVER) return 1;
    if (e->kind == TC_E_DO) in_do = 1;
    if (expr_leaves_body(cc, e->a, in_do) || expr_leaves_body(cc, e->b, in_do) ||
        (e->kind != TC_E_ASSIGN && e->kind != TC_E_WHEN && expr_leaves_body(cc, e->c, in_do))) return 1;
    for (int i = 0; i < e->nlist; i++) if (expr_leaves_body(cc, e->list[i], in_do)) return 1;
    for (int i = 0; i < e->ncases; i++)
        if (expr_leaves_body(cc, e->cases[i].guard, in_do) || expr_leaves_body(cc, e->cases[i].body, in_do)) return 1;
    return stmt_leaves_body(cc, e->block, in_do);
}

static int stmt_leaves_body(tc_check *cc, tc_stmt *s, int in_do) {
    if (!s || s->kind == TC_S_FNDECL || !flow_reachable(cc, s->flow)) return 0;
    if (s->kind == TC_S_RETURN && !in_do) return 1;
    for (int i = 0; i < s->nstmts; i++) if (stmt_leaves_body(cc, s->stmts[i], in_do)) return 1;
    for (int i = 0; i < s->nvars; i++) if (expr_leaves_body(cc, s->vars[i].init, in_do)) return 1;
    if (expr_leaves_body(cc, s->expr, in_do) || expr_leaves_body(cc, s->cond, in_do) ||
        expr_leaves_body(cc, s->update, in_do) || expr_leaves_body(cc, s->iter, in_do) ||
        expr_leaves_body(cc, s->iter_end, in_do) || expr_leaves_body(cc, s->iter_step, in_do)) return 1;
    if (stmt_leaves_body(cc, s->then_s, in_do) || stmt_leaves_body(cc, s->else_s, in_do) ||
        stmt_leaves_body(cc, s->init, in_do)) return 1;
    for (int i = 0; i < s->nscases; i++)
        if (expr_leaves_body(cc, s->scases[i].guard, in_do) || expr_leaves_body(cc, s->scases[i].body_expr, in_do) ||
            stmt_leaves_body(cc, s->scases[i].body_block, in_do)) return 1;
    return 0;
}

/* `TC_S_WHILE, TC_S_DOWHILE, TC_S_FOR` */
static void check_s_loop(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    /* A `for` init binds into the LOOP's own scope, not the enclosing block. Checking
     * it in `sc` put `i` in the surrounding scope, so two sequential loops each
     * declaring `i` collided — `TCE02001 duplicate variable 'i'` on a program the
     * reference accepts (stress corpus: ds_104_perfect_hash_tiny). `foreach` right
     * below already does this; `for` was the odd one out. while/do-while have no init,
     * so `lsc` is just `sc` for them and the path stays shared. */
    tc_scope *lsc = s->init ? tc_scope_new(cc->scratch, sc) : sc;
    tc_scope *lsave = cc->scope; cc->scope = lsc;
    sc = lsc;                                     /* cond/update/body all see the init's bindings */
    int init_ok = s->init && (s->init->kind == TC_S_LET || s->init->kind == TC_S_EXPR);
    if (s->init && !init_ok)
        diag_at(cc, s->init->line, s->init->col, TC_RULE_FOR_INVALID_INITIALIZER, "a for initializer is a local declaration or an expression");
    if (init_ok)   check_stmt(cc, s->init, sc, ret);
    cc->scope = lsc;                              /* check_stmt may have moved it */
    if (s->cond)   cond_operand_ok(cc, s->cond, type_of(cc, s->cond), "a loop condition", TC_RULE_EXPR_NULLABLE_BASIC_CONDITION);
    flow_stamp_condition(cc, s->cond);
    { int ct, dp = 0; if (s->cond && cond_static_truth(cc, s->cond, &ct, &dp) && !ct)   /* always-TRUE loops are
                                                                             * the idiomatic infinite form, exempt */
          diag(cc, s->cond, dp ? TC_RULE_EXPR_KNOWN_CONDITION : TC_RULE_EXPR_CONSTANT_CONDITION, "loop condition is always false%s",
               dp ? " (proven by initializer analysis)" : ""); }
    if (s->update) type_of(cc, s->update);
    if (s->then_s) {
        cc->loopdepth++;
        /* `while (x is Dog)` narrows x in the body via the loop's condition
         * node — and, unlike the old forward model, an assignment on the back
         * edge correctly un-narrows it for the next iteration. */
        check_stmt(cc, s->then_s, sc, ret);
        cc->loopdepth--;
    }
    int truth = s->cond ? s->cond->const_truth : 1;
    if (truth == 1 && !cc->in_dead_code && !flow_reachable(cc, s->end_flow) &&
        flow_reachable(cc, s->flow) && !stmt_leaves_body(cc, s->then_s, 0))
        diag_at(cc, s->line, s->col, TC_RULE_FLOW_INFINITE_LOOP, "this loop never exits");
    cc->scope = lsave;                            /* the loop's bindings do not escape it */
}

/* a bare or suffixed integer literal bound, sign included, against the type it takes */
static int range_literal_in_type(tc_expr *lit, tc_sem_kind k) {
    int neg = lit->kind == TC_E_UNARY && lit->op == TC_TOK_MINUS;
    if (lit->kind == TC_E_UNARY) lit = lit->a;
    uint64_t v = tc_int_literal(lit->tok.start);
    if (neg && v == 0u) return 1;
    switch (k) {
        case TCS_BYTE: return !neg && v <= 255u;
        case TCS_UINT: return !neg;
        default:       return neg ? v <= (uint64_t)INT64_MAX + 1u : v <= (uint64_t)INT64_MAX;
    }
}

static int is_any_int_literal(tc_expr *x) {
    if (x && x->kind == TC_E_UNARY && (x->op == TC_TOK_MINUS || x->op == TC_TOK_PLUS)) x = x->a;
    return x && x->kind == TC_E_INT;
}

static void range_bound_fits(tc_check *cc, tc_stmt *s, tc_expr *bound, tc_sem *type, tc_sem *chosen) {
    if (!is_any_int_literal(bound)) {
        if (type != chosen) diag_at(cc, s->line, s->col, TC_RULE_TYPE_MISMATCH, "range bounds must have one integer type, with no implicit conversion");
    } else if (!int_literal_fits(bound, chosen->kind)) {
        diag_at(cc, s->line, s->col, TC_RULE_TYPE_MISMATCH, "range bounds must have one integer type, with no implicit conversion");
    } else if (!range_literal_in_type(bound, chosen->kind)) {
        diag_at(cc, s->line, s->col, TC_RULE_LITERAL_OUT_OF_RANGE, "range bound literal does not fit the iterator type");
    }
}

/* the one integer type of a range's bounds: the annotation, else the typed bound a literal adapts to (spec 2.10.7.2) */
static tc_sem *range_bounds_type(tc_check *cc, tc_stmt *s, tc_sem *ann, tc_sem *start, tc_sem *end) {
    #define TC_ISINT(t) ((t) && ((t)->kind == TCS_INT || (t)->kind == TCS_UINT || (t)->kind == TCS_BYTE))
    if (ann && ann->kind == TCS_NULLABLE) ann = ann->elem;
    tc_sem *chosen = NULL;
    if (ann) chosen = TC_ISINT(ann) ? ann : NULL;
    else if (is_int_literal(s->iter) && TC_ISINT(end)) chosen = end;
    else if (is_int_literal(s->iter_end) && TC_ISINT(start)) chosen = start;
    else if (is_any_int_literal(s->iter) && TC_ISINT(end) && int_literal_fits(s->iter, end->kind)) chosen = end;
    else if (is_any_int_literal(s->iter_end) && TC_ISINT(start) && int_literal_fits(s->iter_end, start->kind)) chosen = start;
    else if (TC_ISINT(start)) chosen = start;
    if (chosen && TC_ISINT(start) && TC_ISINT(end)) {
        range_bound_fits(cc, s, s->iter, start, chosen);
        range_bound_fits(cc, s, s->iter_end, end, chosen);
    }
    #undef TC_ISINT
    return chosen;
}

static int iterator_protocol_complete(tc_check *cc, tc_sem *it) {
    tc_sem *has = member_type(cc, NULL, it, "hasNext", 7);
    tc_sem *nxt = member_type(cc, NULL, it, "next", 4);
    return has && has->kind == TCS_FUNCTION && has->elem && has->elem->kind == TCS_BOOL &&
           nxt && nxt->kind == TCS_FUNCTION && nxt->elem && nxt->elem->kind == TCS_TUPLE && nxt->elem->nmembers == 2;
}

/* `TC_S_FOREACH` */
static void check_s_foreach(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    tc_scope *fsc = tc_scope_new(cc->scratch, sc);
    int status_loop = status_loop_begin(cc, s);
    cc->element_base = s->iter;
    tc_sem *iter = s->iter ? type_of(cc, s->iter) : NULL;
    untyped_empty_use(cc, s->iter);
    if (s->iter && s->iter->kind == TC_E_CALL && !s->is_range) {   /* `co(args)`: iterates the instance, its arguments saved */
        tc_sem *ct = type_of(cc, s->iter->a);
        if (ct && ct->kind == TCS_NOMINAL && ct->decl == &tc_b_coroutine) { iter = ct; s->coro_inst = ct; }
    }
    tc_sem *iend = s->iter_end ? type_of(cc, s->iter_end) : NULL;
    tc_sem *istep = s->iter_step ? type_of(cc, s->iter_step) : NULL;
    tc_sem *vann0 = s->is_range && s->var1type ? tc_lower_type_scoped(cc->sem, cc->scope, s->var1type) : NULL;
    tc_sem *rng = NULL;
    if (s->is_range) {                               /* range start/end/step must be non-float integers */
        #define TC_NONINT(t) ((t) && !unknown_operand((t)->kind) && (t)->kind != TCS_INT && (t)->kind != TCS_UINT && (t)->kind != TCS_BYTE)
        if (TC_NONINT(iter))      diag_at(cc, s->line, s->col, TC_RULE_FOREACH_NOT_ITERABLE, "range start must be a non-floating point integer");
        else if (TC_NONINT(iend)) diag_at(cc, s->line, s->col, TC_RULE_FOREACH_NOT_ITERABLE, "range end must be a non-floating point integer");
        else if (TC_NONINT(istep)) diag_at(cc, s->line, s->col, TC_RULE_FOREACH_NOT_ITERABLE, "range step must be a non-floating point integer");
        else {
            tc_expr *sl = s->iter_step && s->iter_step->kind == TC_E_UNARY && (s->iter_step->op == TC_TOK_MINUS || s->iter_step->op == TC_TOK_PLUS)
                        ? s->iter_step->a : s->iter_step;
            if (sl && sl->kind == TC_E_INT && sl->tok.start && tc_int_literal(sl->tok.start) == 0)
                diag_at(cc, s->line, s->col, TC_RULE_FOREACH_ZERO_STEP, "range step cannot be zero");
        }
        #undef TC_NONINT
        rng = range_bounds_type(cc, s, vann0, iter, iend);
    }
    tc_sem *elem = s->is_range ? (rng ? rng : P(cc, TCS_INT))
                 : (iter && iter->kind == TCS_ARRAY) ? read_through(cc, iter, iter->elem)
                 : is_string_sem(iter) ? P(cc, TCS_STRING) : P(cc, TCS_ANY);
    if (!s->is_range && iter && iter->kind == TCS_ARRAY && iter->elem->kind == TCS_VOID)
        diag(cc, s->iter, TC_RULE_EXPR_VOID_VALUE, "'void' has no value - a 'void[]' has no element to read");
    if (!s->is_range) unchecked_element(cc, s->iter, NULL);
    int iter_coro = !s->is_range && iter && iter->kind == TCS_NOMINAL && iter->decl == &tc_b_coroutine;
    if (iter_coro) {   /* foreach over a coroutine: resume-driven */
        if (!s->coro_inst)
            diag_at(cc, s->line, s->col, TC_RULE_FOREACH_NOT_ITERABLE, "a coroutine is iterated by calling it: 'foreach v in co(args)'");
        tc_sem *F = iter->nmembers > 0 ? iter->members[0] : NULL;
        if (F && F->kind == TCS_FUNCTION) {
            if (F->elem && F->elem->kind == TCS_TUPLE && s->ntnames != F->elem->nmembers)
                diag_at(cc, s->line, s->col, TC_RULE_TUPLE_ARITY, "this coroutine produces %d values: foreach binds one name per value", F->elem->nmembers);
            else if (s->ntnames && !(F->elem && F->elem->kind == TCS_TUPLE))
                diag_at(cc, s->line, s->col, TC_RULE_TUPLE_ARITY, "a foreach tuple binding needs a coroutine with a tuple result");
            if (F->elem && F->elem->kind == TCS_VOID)
                diag_at(cc, s->line, s->col, TC_RULE_FOREACH_NOT_ITERABLE, "foreach over a coroutine requires a non-void yield type");
            elem = F->elem ? F->elem : P(cc, TCS_ANY);
        }
    }
    if (s->ntnames && !iter_coro)
        diag_at(cc, s->line, s->col, TC_RULE_TUPLE_ARITY, "a foreach tuple binding takes a coroutine call: 'foreach (a, b) in co(args)'");
    tc_sem *kty = NULL, *vty = NULL;              /* a custom `Iterable<U, V>` yields key/value via getIterator */
    tc_sem *found_gi = NULL;
    tc_sem *iterb = iter && iter->kind == TCS_NULLABLE ? iter->elem : iter;   /* narrowed-nullable iterables */
    if (!s->is_range && !iter_coro && iterb && iterb->kind == TCS_NOMINAL && !is_strenum_sem(iterb)) {
        tc_sem *gi = member_type(cc, NULL, iterb, "getIterator", 11);
        if (gi && gi->kind == TCS_FUNCTION) found_gi = gi;
        if (gi && gi->kind == TCS_FUNCTION && gi->elem && gi->elem->kind == TCS_NOMINAL && gi->elem->nmembers >= 2)
            { kty = gi->elem->members[0]; vty = gi->elem->members[1]; }   /* Iterator<U=key, V=value> */
        if (!kty && gi && gi->kind == TCS_FUNCTION && gi->elem && gi->elem->kind == TCS_NOMINAL) {
            /* custom iterator class (any generic arity): key/value from ITS next() -> (U, V).
             * Without this rung the value var typed `any`, a variant element lost its identity,
             * and match arms silently became never-matching value-compares (caught by TCE900). */
            tc_sem *nx2 = member_type(cc, NULL, gi->elem, "next", 4);
            if (nx2 && nx2->kind == TCS_FUNCTION && nx2->elem && nx2->elem->kind == TCS_TUPLE && nx2->elem->nmembers >= 2)
                { kty = nx2->elem->members[0]; vty = nx2->elem->members[1]; }
        }
        if (!kty) {                               /* DIRECT iterator (reference protocol): hasNext + next() -> (U, V) */
            tc_sem *nx = member_type(cc, NULL, iterb, "next", 4);
            if (nx && nx->kind == TCS_FUNCTION && nx->elem && nx->elem->kind == TCS_TUPLE && nx->elem->nmembers >= 2)
                { kty = nx->elem->members[0]; vty = nx->elem->members[1]; found_gi = nx; }
        }
        tc_sem *stepper = !found_gi ? NULL
                        : !gi || gi->kind != TCS_FUNCTION ? iterb
                        : gi->elem && gi->elem->kind == TCS_NOMINAL ? gi->elem : NULL;
        s->direct_iter = stepper && (!gi || gi->kind != TCS_FUNCTION);
        s->iterator_sem = stepper;
        if (stepper && !iterator_protocol_complete(cc, stepper))
            diag_at(cc, s->line, s->col, TC_RULE_FOREACH_NOT_ITERABLE, "an iterator needs hasNext() -> bool and next() -> (K, V)");
    }
    if (!s->is_range && !iter_coro && iter) {
        tc_sem *it = iter->kind == TCS_NULLABLE ? iter->elem : iter;
        int bad = iter->kind == TCS_NULLABLE ||
                  it->kind == TCS_INT || it->kind == TCS_UINT || it->kind == TCS_BYTE ||
                  it->kind == TCS_F32 || it->kind == TCS_F64 || it->kind == TCS_BOOL ||
                  it->kind == TCS_NULL || it->kind == TCS_FUNCTION ||
                  it->kind == TCS_STRUCT || it->kind == TCS_TUPLE;   /* foreach over a struct emitted a HANG */
        if (!bad && it->kind == TCS_NOMINAL && !found_gi && !is_strenum_sem(it)) bad = 1;
        if (bad) diag_general(cc, s->line, s->col, TC_RULE_FOREACH_NOT_ITERABLE, "type is not iterable in a foreach");
    }
    /* an explicit value-var annotation (`foreach x : T in …`) pins the element type */
    tc_sem *vann = s->var1type ? tc_lower_type_scoped(cc->sem, cc->scope, s->var1type) : NULL;
    if (sem_readonly(iter)) {
        kty = read_through(cc, iter, kty); vty = read_through(cc, iter, vty); vann = read_through(cc, iter, vann);
    }
    /* Range loops: hand codegen the loop variable's type. The compare's SIGNEDNESS comes from
     * it — a uint range crossing 2^63 must compare unsigned, and codegen has no other way to
     * know (it used to hardwire i64: a u64 range whose limit "looks negative" ran 0 iterations,
     * the same bug the reference fixed with its FORII/FORIU split). */
    if (s->is_range) s->range_sem = vann ? vann : elem;
    /* `foreach key, value`: the parser stores var1 = value, var2 = key (as arrays: var1 = element, var2 = index) */
    if (s->var1) { tc_sym *y = tc_scope_add(fsc, TC_SYM_VAR, s->var1, s->var1len, NULL); y->type = vann ? vann : (vty ? vty : elem); y->is_iter = 1; y->flow_origin = &s->var1;
                   tc_typerec *tr = record_type(cc, s->var1, s->var1len, s->var1line ? s->var1line : s->line, (tc_sem *)y->type);
                   if (tr && s->var1type && s->var1type->kind == TC_T_NAME)   /* show the annotation's name (e.g. the `integer` alias), not the expanded type */
                       tr->display = tc_arena_strndup(cc->scratch, s->var1type->name, s->var1type->namelen); }
    if (s->var2) { tc_sym *y = tc_scope_add(fsc, TC_SYM_VAR, s->var2, s->var2len, NULL); y->type = kty ? kty : P(cc, TCS_UINT); y->is_iter = 1; y->flow_origin = &s->var2;
                   record_type(cc, s->var2, s->var2len, s->var2line ? s->var2line : s->line, (tc_sem *)y->type); }
    for (int i = 0; i < s->ntnames; i++) {
        for (int j = 0; j < i; j++)
            if (s->tlens[i] == s->tlens[j] && !(s->tlens[i] == 1 && s->tnames[i][0] == '_') &&
                memcmp(s->tnames[i], s->tnames[j], (size_t)s->tlens[i]) == 0)
                diag_at(cc, s->line, s->col, TC_RULE_PATTERN_DUPLICATE_BINDING, "duplicate binding '%.*s' in destructuring pattern", s->tlens[i], s->tnames[i]);
        if (s->tlens[i] == 1 && s->tnames[i][0] == '_') continue;
        tc_sym *y = tc_scope_add(fsc, TC_SYM_VAR, s->tnames[i], s->tlens[i], NULL);
        y->type = elem && elem->kind == TCS_TUPLE && i < elem->nmembers ? elem->members[i] : P(cc, TCS_ANY);
        y->is_iter = 1;
    }
    cc->scope = fsc;
    if (s->then_s) {
        cc->loopdepth++;
        check_stmt(cc, s->then_s, fsc, ret);
        cc->loopdepth--;
    }
    cc->nstatus_loops -= status_loop;
    cc->scope = sc;
}

/* `TC_S_FNDECL` */
static void check_s_fndecl(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    if (s->fndecl && s->fndecl->name) {
        if (s->fndecl->ngenerics > TC_MAX_GENERICS)
            diag_at(cc, s->fndecl->line, s->fndecl->col, TC_RULE_GENERIC_PARAMETER_LIMIT, "'%.*s' declares %d type parameters: a declaration takes at most %d",
                    s->fndecl->namelen, s->fndecl->name, s->fndecl->ngenerics, TC_MAX_GENERICS);
        tc_sym *clash = tc_scope_lookup_local(sc, s->fndecl->name, s->fndecl->namelen);
        if (clash && clash->kind != TC_SYM_FN)
            diag_at(cc, s->fndecl->line, s->fndecl->col, TC_RULE_DECL_DUPLICATE_NAME, "'%.*s' is already declared in this block", s->fndecl->namelen, s->fndecl->name);
        for (int o = 0; clash && clash->kind == TC_SYM_FN && o < clash->noverloads; o++) {   /* spec 2.5.9: nested functions overload as at the top level */
            tc_decl *prev = clash->overloads[o];
            if (!prev || prev == s->fndecl) continue;
            if (prev->ngenerics > 0 || s->fndecl->ngenerics > 0)
                { diag_at(cc, s->fndecl->line, s->fndecl->col, TC_RULE_FUNCTION_GENERIC_OVERLOAD, "generic function '%.*s' cannot be overloaded", s->fndecl->namelen, s->fndecl->name); break; }
            if (prev->nparams != s->fndecl->nparams) continue;
            int ov = params_overlap(cc, sc, s->fndecl->params, prev->params, prev->nparams);
            if (ov == 1) { diag_at(cc, s->fndecl->line, s->fndecl->col, TC_RULE_FUNCTION_DUPLICATE_OVERLOAD, "duplicate function overload '%.*s'", s->fndecl->namelen, s->fndecl->name); break; }
            if (ov == 2) { diag_at(cc, s->fndecl->line, s->fndecl->col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD, "ambiguous function overload '%.*s': it differs from another only in 'mut' or a top-level 'const'", s->fndecl->namelen, s->fndecl->name); break; }
        }
        tc_sym *y = tc_scope_add(sc, TC_SYM_FN, s->fndecl->name, s->fndecl->namelen, s->fndecl);
        int sv = cc->collecting; cc->collecting = 0;   /* nested returns must not leak */
        /* …and neither does the enclosing loop: a nested `fn` is a function boundary, so a
         * `break` inside it has no loop to leave (same rule as a lambda body). */
        int svld = cc->loopdepth, sv_do = cc->in_do; cc->loopdepth = 0; cc->in_do = 0;
        s->fndecl->is_nested = 1;                 /* codegen lifts it at the declaration (lower_s_fndecl) */
        tc_trial_declared(s->fndecl);
        y->type = fn_sig(cc, s->fndecl);
        check_fn_generic_use(cc, s->fndecl);
        if (!cc->concrete_instance) {
            check_generic_shadow(cc, sc, s->fndecl->generics, s->fndecl->ngenerics, NULL, 0, s->fndecl->line, s->fndecl->col);
            check_generic_constraints(cc, s->fndecl->generics, s->fndecl->ngenerics, s->fndecl->line, s->fndecl->col);
        }
        check_rest_decl(cc, s->fndecl->line, s->fndecl->col, s->fndecl->params, s->fndecl->nparams, s->fndecl->rest_bad,
                        s->fndecl->is_cfn ? "a coroutine function" : NULL);
        cc->lambda_depth++;
        save_nested_home(cc, s->fndecl, sc);
        check_fn(cc, s->fndecl, sc);
        cc->lambda_depth--;
        {
            tc_scope *as = sc;
            if (s->fndecl->ngenerics) { as = tc_scope_new(cc->scratch, sc); bind_generics(cc, as, s->fndecl->generics, s->fndecl->ngenerics); }
            cc->scope = as;
            check_callable_annotations(cc, s->fndecl->params, s->fndecl->nparams, s->fndecl->ret);
            cc->scope = sc;
        }
        cc->loopdepth = svld; cc->in_do = sv_do;
        cc->collecting = sv;
    }
    cc->scope = sc;
}

/* Spec 2.10.3: the forms that stand as a statement for their effect. */
static int expr_has_effect(const tc_expr *e) {
    switch (e->kind) {
        case TC_E_CALL: case TC_E_NEW: case TC_E_ASSIGN: case TC_E_POSTOP: case TC_E_THROW: case TC_E_YIELD:
        case TC_E_SPAWN: case TC_E_WITH: case TC_E_WHEN: case TC_E_STRCONS: case TC_E_UNREACHABLE: case TC_E_ERROR:
            return 1;
        case TC_E_UNARY: return e->op == TC_TOK_INC || e->op == TC_TOK_DEC;
        default: return 0;
    }
}

/* `TC_S_EXPR` */
static void check_s_expr(tc_check *cc, tc_stmt *s) {
    if (!s->expr) return;
    const void *outer = cc->dropped_expr;
    cc->dropped_expr = s->expr; cc->expect_node = s->expr; cc->expect_type = NULL;
    type_of(cc, s->expr);
    cc->dropped_expr = outer;
    if (!expr_has_effect(s->expr))
        diag(cc, s->expr, TC_RULE_EXPR_UNUSED_VALUE, "the value of this expression is not used: the statement has no effect");
}

static void check_stmt(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret) {
    if (!s) return;
    cc->scope = sc;
    switch (s->kind) {
        case TC_S_LET: check_s_let(cc, s, sc, ret); break;
        case TC_S_RETURN: check_s_return(cc, s, sc, ret); break;
        case TC_S_EXPR: check_s_expr(cc, s); break;
        case TC_S_BREAK: case TC_S_CONTINUE: check_s_break(cc, s, sc, ret); break;
        case TC_S_IF: check_s_if(cc, s, sc, ret); break;
        case TC_S_WHILE: case TC_S_DOWHILE: case TC_S_FOR: check_s_loop(cc, s, sc, ret); break;
        case TC_S_FOREACH: check_s_foreach(cc, s, sc, ret); break;
        case TC_S_BLOCK:  check_block(cc, s, sc, ret); cc->scope = sc; break;
        case TC_S_FNDECL: check_s_fndecl(cc, s, sc, ret); break;
        case TC_S_MATCH: check_s_match(cc, s, sc, ret); break;
        case TC_S_SELECT: check_s_select(cc, s, sc, ret); break;
        default: break;
    }
}

/* The result of a cfn with no annotation: its yields and its returns have one type */
tc_sem *cfn_result(tc_check *cc) {
    tc_sem *y = cc->yield_lub->type;
    if (!cc->collected) return y;
    tc_sem *c = cc->collected->type;
    tc_expr *ue = (tc_expr *)cc->yield_empty;
    tc_sem *j = join_untyped_empty(cc, &ue, y, (tc_expr *)cc->collected_empty, c);
    cc->yield_empty = ue;
    if (!j) j = join_more_types(cc, y, c, &cc->yield_lub->unused, cc->collected->unused);
    if (j->kind == TCS_ERROR) {
        tc_sem *ad = num_literal_join((tc_expr *)cc->yield_lit, y, (tc_expr *)cc->collected_lit, c);
        if (ad) j = ad;
    }
    if (j->kind == TCS_ERROR) { diag_at(cc, ((tc_decl *)cc->cur_decl) ? ((tc_decl *)cc->cur_decl)->line : 0, 0, TC_RULE_FUNCTION_NO_COMMON_RESULT_TYPE, "yielded and returned values have no common type - the result type cannot be inferred"); return y; }
    return j;
}

/* A coroutine must be able to suspend: it has a block body and a `yield` in it */
void check_cfn_body(tc_check *cc, const tc_stmt *block, uint32_t line, uint32_t col) {
    if (!block) diag_at(cc, line, col, TC_RULE_COROUTINE_NO_YIELD, "a coroutine function has no 'yield' in an expression body: use 'fn', or a block with 'yield'");
    else if (!stmt_has_yield(block)) diag_at(cc, line, col, TC_RULE_COROUTINE_NO_YIELD, "this coroutine function has no 'yield': declare it with 'fn'");
}

/* What the fall-through off a block body means, for `result` the body's declared or inferred
 * type. Asked of every function, method and lambda. */
/* Spec 3.4.4: an inferred result whose values all are `empty`, an untyped empty array, has no element type. */
int check_result_has_type(tc_check *cc, const tc_expr *empty, uint32_t line, uint32_t col) {
    if (empty)
        diag_at(cc, line, col, TC_RULE_LITERAL_UNTYPED_EMPTY_ARRAY, "an empty array literal has no type from its context: write the result type");
    return empty != NULL;
}

/* The result a fall-through off an inferred body is judged by: an untyped empty result is still a value. */
static tc_sem *end_result(tc_sem *inferred, const tc_expr *empty) {
    return empty && empty->sem ? (tc_sem *)empty->sem : inferred;
}

/* A written result type that names nothing in scope: its error is the annotation's, so the body's end is not judged by it. */
static int result_names_nothing(tc_scope *sc, const tc_type *t, const tc_sem *ret) {
    return t && ret && ret->kind == TCS_NAMED && t->kind == TC_T_NAME && t->ngargs == 0 && !tc_scope_lookup(sc, t->name, t->namelen);
}

void check_body_end(tc_check *cc, tc_sem *result, int is_cfn, void *end_flow, uint32_t line, uint32_t col) {
    if (!end_flow || !flow_reachable(cc, end_flow)) return;
    if (is_cfn)
        diag_at(cc, line, col, TC_RULE_COROUTINE_MISSING_RETURN, "a path reaches the end of this coroutine's body: end it with 'return'");
    else if (result && result->kind == TCS_NEVER)
        diag_at(cc, line, col, TC_RULE_FUNCTION_NEVER_RETURNS, "a function that returns 'never' cannot reach its end");
    else if (result && result->kind != TCS_VOID && result->kind != TCS_ANY && result->kind != TCS_ERROR)
        diag_at(cc, line, col, TC_RULE_FUNCTION_MISSING_RETURN, "missing return: not all paths return a value");
}

/* The yield input of a cfn declaration, with its parameters typed as the scope `fs` types them */
static tc_sem *cfn_inputs(tc_check *cc, tc_decl *d, tc_scope *fs) {
    tc_sem **pr = (tc_sem **)tc_arena_alloc(cc->scratch, sizeof(tc_sem *) * (size_t)(d->nparams + 1));
    for (int i = 0; i < d->nparams; i++) {
        tc_param *pm = &d->params[i];
        tc_sym *y = pm->name ? tc_scope_lookup(fs, pm->name, pm->namelen) : NULL;
        pr[i] = y && y->type ? y->type : pm->type ? tc_lower_type_scoped(cc->sem, fs, pm->type) : P(cc, TCS_ANY);
    }
    return coro_input_sem(cc, pr, d->nparams);
}

void check_fn(tc_check *cc, tc_decl *d, tc_scope *parent) {
    if (cc->checking_again && !d->body_stale && !d->is_nested) return;
    const void *sav_unit = tl_body_unit;
    if (!d->is_nested) tl_body_unit = d;
    check_dup_params(cc, d->params, d->nparams, d->line, d->col);   /* TCE05006 */
    void *sav_asgn = cc->asgn; int sav_nasgn = cc->nasgn, sav_cap = cc->asgn_cap, sav_cv = cc->census_valid;
    cc->asgn = NULL; cc->nasgn = cc->asgn_cap = 0; cc->census_valid = 1;
    if (d->body_block) census_stmt(cc, d->body_block);
    else census_expr(cc, d->body_expr);
    tc_scope *fs = tc_scope_new(cc->scratch, parent); fs->fn_boundary = 1;
    bind_generics(cc, fs, d->generics, d->ngenerics);
    cc->scope = fs;
    for (int i = 0; i < d->nparams; i++) {
        tc_param *pm = &d->params[i];
        if (!pm->name) continue;
        tc_sym *y = tc_scope_add(fs, TC_SYM_PARAM, pm->name, pm->namelen, NULL);
        y->flow_origin = pm;
        y->type = pm->type ? tc_lower_type_scoped(cc->sem, fs, pm->type)
                           : (pm->def ? type_of(cc, pm->def) : P(cc, TCS_ANY));  /* infer from default */
        y->fixed = !pm->is_mut;   /* parameters are immutable unless `mut` */
    }
    tc_sem *ret = d->ret ? tc_lower_type_scoped(cc->sem, fs, d->ret) : NULL;
    check_guard_result(cc, d->params, d->nparams, d->ret);
    void *savret = cc->cur_ret; cc->cur_ret = ret;
    void *savdecl = cc->cur_decl; cc->cur_decl = d;
    void *savyl = cc->yield_lub, *savyl_e = cc->yield_empty; cc->yield_lub = NULL; cc->yield_empty = NULL;
    int sav_cfn = cc->in_cfn; cc->in_cfn = d->is_cfn;
    void *sav_ci = cc->coro_input;
    cc->coro_input = d->is_cfn ? cfn_inputs(cc, d, fs) : NULL;
    check_params(cc, d->params, d->nparams, fs, parent, NULL, d->line, d->col, 0);
    if (d->body_block) {
        check_block_in(cc, d->body_block, fs, ret);
    } else if (d->body_expr) {
        if (ret && ret->kind != TCS_ANY && joins_branches(d->body_expr)) cc->join_expected = ret;
        if (ret) { cc->expect_node = d->body_expr; cc->expect_type = ret; }
        tc_mark_inbox_use(d->body_expr, 2);
        cc->tail_node = d->body_expr;
        tc_sem *t = type_of(cc, d->body_expr);
        cc->join_expected = NULL;
        if (ret && ret->kind != TCS_ANY && !assignable_ctx(cc, d->body_expr, t, ret))
            diag_general(cc, d->body_expr->line, d->body_expr->col, fit_code(cc, d->body_expr, t, ret, TC_RULE_TYPE_MISMATCH), "function body not assignable to the declared return type");
        else if (ret && names_scope_param(cc, ret, 0) && !strict_generic_ret(cc, d->body_expr, t, ret)) {   /* `-> T` is a T for every instantiation */
            diag(cc, d->body_expr, TC_RULE_TYPE_MISMATCH, "function body is not the result type for every instantiation of the type parameter it names");
            diag_explain(cc, t, ret);
        }
    }
    if (d->is_cfn && (d->body_block || d->body_expr)) check_cfn_body(cc, d->body_block, d->line, d->col);
    cc->coro_input = sav_ci;
    cc->cur_ret = savret;
    cc->cur_decl = savdecl;
    cc->yield_lub = savyl; cc->yield_empty = savyl_e;
    cc->in_cfn = sav_cfn;
    cc->scope = parent;
    check_unused_locals(cc, d->body_block, d->body_expr);
    free(cc->asgn); cc->asgn = sav_asgn; cc->nasgn = sav_nasgn; cc->asgn_cap = sav_cap; cc->census_valid = sav_cv;
    if (d->body_block && !result_names_nothing(fs, d->ret, ret)) check_body_end(cc, ret ? ret : end_result(infer_fn_ret(cc, d), d->ret_empty), d->is_cfn, d->end_flow, d->line, d->col);
    if (!d->ret) {
        tc_sem *inferred = infer_fn_ret(cc, d);
        check_result_has_type(cc, d->ret_empty, d->line, d->col);
        if (d->ngenerics && !d->ret_recursive && result_has_deferred_type(inferred))
            diag_at(cc, d->line, d->col, TC_RULE_FUNCTION_NO_COMMON_RESULT_TYPE, "cannot infer a common result across specializations. Declare the return type");
    }
    if (d->name) record_type(cc, d->name, d->namelen, d->line, infer_fn_ret(cc, d));   /* `@Type(T)` (no name) on the line before a fn checks its return type */
    if (!d->ret && d->ret_recursive)
        diag_at(cc, d->line, d->col, TC_RULE_FUNCTION_RECURSIVE_RESULT_TYPE, "function '%.*s' calls itself: declare its result type", d->namelen, d->name);
    tl_body_unit = sav_unit;
}

/* Check a class/impl method body with `this`/`Self` bound to the enclosing
 * class nominal, plus the method's generics and params. */
/* `this` (and `Self`) inside a method of a GENERIC class is `Class<T, U, …>`, not a bare
 * `Class`. Typing it bare made `fn setInnerValue(v: T) -> Container<T> { return this }`
 * depend on bare-vs-parameterised being freely interchangeable — which is exactly the hole
 * that let `Box<int>` launder into `Box<string>`. Building the
 * self-reference with the class's OWN parameters as arguments states the truth instead, so
 * assignability needs no special case. */
tc_sem *self_nominal(tc_check *cc, tc_scope *sc, tc_decl *cd) {
    if (!cd) return NULL;
    if (cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_NAME) {
        int bl; const char *bn = tc_decl_basename(cd, &bl);
        tc_type written; memset(&written, 0, sizeof written);
        written.kind = TC_T_NAME; written.name = bn; written.namelen = bl;
        tc_type *gargs[TC_MAX_GENERICS], gnames[TC_MAX_GENERICS];
        int ng = cd->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : cd->ngenerics;
        for (int i = 0; i < ng; i++) {
            memset(&gnames[i], 0, sizeof gnames[i]);
            gnames[i].kind = TC_T_NAME; gnames[i].name = cd->generics[i].name; gnames[i].namelen = cd->generics[i].namelen;
            gargs[i] = &gnames[i];
        }
        written.gargs = ng > 0 ? gargs : NULL; written.ngargs = ng;
        return tc_lower_type_scoped(cc->sem, sc, &written);
    }
    if (cd->ngenerics <= 0) return tc_sem_nominal(cc->sem, cd, cd->name, cd->namelen);
    tc_sem **args = tc_arena_alloc(cc->scratch, sizeof *args * (size_t)cd->ngenerics);
    for (int i = 0; i < cd->ngenerics; i++) {
        tc_type ref; memset(&ref, 0, sizeof ref);
        ref.kind = TC_T_NAME; ref.name = cd->generics[i].name; ref.namelen = cd->generics[i].namelen;
        args[i] = tc_lower_type_scoped(cc->sem, sc, &ref);
    }
    return tc_sem_nominal_g(cc->sem, cd, cd->name, cd->namelen, args, cd->ngenerics);
}

void check_method(tc_check *cc, tc_decl *clsdecl, tc_method *m, tc_scope *parent) {
    if (cc->checking_again && !m->body_stale) return;
    const void *sav_unit = tl_body_unit; tl_body_unit = m;
    check_dup_params(cc, m->params, m->nparams, m->line, m->col);   /* TCE05006 */
    int sav_nasgn = cc->nasgn, sav_cv = cc->census_valid;
    cc->nasgn = 0; cc->census_valid = 1;
    if (m->body_block) census_stmt(cc, m->body_block);
    else census_expr(cc, m->body_expr);
    tc_scope *ms = tc_scope_new(cc->scratch, parent); ms->fn_boundary = 1;
    bind_generics(cc, ms, clsdecl->generics, clsdecl->ngenerics);
    tc_sem *thisT = self_nominal(cc, ms, clsdecl);      /* Class<T,…>, not bare Class */
    tc_scope_add(ms, TC_SYM_TYPE, "Self", 4, clsdecl);     /* `Self` lowers to the class nominal */
    bind_generics(cc, ms, m->generics, m->ngenerics);
    tc_scope *save = cc->scope; cc->scope = ms;
    for (int i = 0; i < m->nparams; i++) {
        tc_param *pm = &m->params[i];
        if (!pm->name) continue;
        tc_sym *y = tc_scope_add(ms, TC_SYM_PARAM, pm->name, pm->namelen, NULL);
        y->flow_origin = pm;
        y->type = pm->type ? tc_lower_type_scoped(cc->sem, ms, pm->type)
                           : (pm->def ? type_of(cc, pm->def) : P(cc, TCS_ANY));
        if (m->is_static) pm->sem = y->type;
        y->fixed = !pm->is_mut;
    }
    int sav_init = cc->in_init;
    cc->in_init = (m->namelen == 4 && memcmp(m->name, "init", 4) == 0);
    tc_sem *ret = m->ret ? tc_lower_type_scoped(cc->sem, ms, m->ret) : NULL;
    check_guard_result(cc, m->params, m->nparams, m->ret);
    if (m->is_static && ret) m->sem_ret = ret;

    void *saveThis = cc->this_type; cc->this_type = thisT;
    int saveStatic = cc->in_static; cc->in_static = m->is_static;
    void *savret = cc->cur_ret; cc->cur_ret = ret;
    void *savdecl = cc->cur_decl; cc->cur_decl = NULL;   /* method generics aren't a tc_decl: the class's and the method's own are found through cur_method */
    void *savmeth = cc->cur_method; cc->cur_method = m;
    void *savyl = cc->yield_lub, *savyl_e = cc->yield_empty; cc->yield_lub = NULL; cc->yield_empty = NULL;
    check_params(cc, m->params, m->nparams, ms, parent, clsdecl, m->line, m->col, tc_method_answers_to(m, "[]=", 3));
    tc_dataflow_reset();
    if (!ret && (m->body_block || m->body_expr)) {
        tc_sem *inferred = infer_method_ret(cc, clsdecl, m);
        check_result_has_type(cc, m->ret_empty, m->line, m->col);
        if ((clsdecl->ngenerics || m->ngenerics) && !m->ret_recursive && result_has_deferred_type(inferred))
            diag_at(cc, m->line, m->col, TC_RULE_FUNCTION_NO_COMMON_RESULT_TYPE, "cannot infer a common result across specializations. Declare the return type");
    }
    if (m->body_block) {
        check_block_in(cc, m->body_block, ms, ret);
        if (!result_names_nothing(ms, m->ret, ret)) check_body_end(cc, ret ? ret : end_result(infer_method_ret(cc, clsdecl, m), m->ret_empty), 0, m->end_flow, m->line, m->col);
    } else if (m->body_expr) {
        if (ret && ret->kind != TCS_ANY && joins_branches(m->body_expr)) cc->join_expected = ret;
        if (ret) { cc->expect_node = m->body_expr; cc->expect_type = ret; }
        cc->tail_node = m->body_expr;
        tc_sem *t = type_of(cc, m->body_expr);
        cc->join_expected = NULL;
        if (cc->in_init && !ret && t->kind != TCS_VOID && t->kind != TCS_ANY && t->kind != TCS_ERROR && t->kind != TCS_NEVER)
            diag(cc, m->body_expr, TC_RULE_CLASS_BAD_INIT, "'init' returns nothing: its body is a statement block, not a value");
        if (ret && ret->kind != TCS_ANY && !assignable_ctx(cc, m->body_expr, t, ret))
            diag(cc, m->body_expr, fit_code(cc, m->body_expr, t, ret, TC_RULE_TYPE_MISMATCH), "method body not assignable to the declared return type");
        else if (ret && names_scope_param(cc, ret, 0) && !strict_generic_ret(cc, m->body_expr, t, ret)) {   /* `-> T` is a T for every instantiation */
            diag(cc, m->body_expr, TC_RULE_TYPE_MISMATCH, "method body is not the result type for every instantiation of the type parameter it names");
            diag_explain(cc, t, ret);
        }
    }
    if (cc->in_init && clsdecl && clsdecl->aliased && clsdecl->aliased->kind != TC_T_IMPL) check_init_flow(cc, clsdecl, m, ms);
    if (!cc->in_init && !m->ret && (m->body_expr || m->body_block) && (infer_method_ret(cc, clsdecl, m), m->ret_recursive))
        diag_at(cc, m->line, m->col, TC_RULE_FUNCTION_RECURSIVE_RESULT_TYPE, "method '%.*s' calls itself: declare its result type", m->namelen, m->name);
    cc->this_type = saveThis;
    cc->in_static = saveStatic;
    cc->cur_ret = savret;
    cc->cur_decl = savdecl; cc->cur_method = savmeth;
    cc->yield_lub = savyl; cc->yield_empty = savyl_e;
    cc->in_init = sav_init;
    check_unused_locals(cc, m->body_block, m->body_expr);
    cc->nasgn = sav_nasgn; cc->census_valid = sav_cv;
    cc->scope = save;
    tl_body_unit = sav_unit;
}

/* Infer (or lower) a function's return type. Recursive occurrences contribute
 * `never` (drop out of the LUB) so self-recursion with a base case converges;
 * a genuinely base-case-free cycle yields `never` → reported as TCE10010 by the
 * caller. Memoized on `d->sem_ret`. */
tc_sem *infer_fn_ret(tc_check *cc, tc_decl *d) {
    if (d->ret) return tc_lower_type_scoped(cc->sem, cc->scope, d->ret);
    if (d->sem_ret) return (tc_sem *)d->sem_ret;
    for (int i = 0; i < tl_ninfer; i++)
        if (tl_inferstack[i] == d) {                     /* recursive occurrence */
            for (int j = i; j < tl_ninfer; j++) tl_inferstack[j]->ret_recursive = 1;
            tl_provisional = 1;
            return P(cc, TCS_NEVER);
        }
    if (tl_ninfer < 64) tl_inferstack[tl_ninfer++] = d;
    int prov_mark = tl_nprov;
    const void *sav_unit = tl_body_unit;
    if (!d->is_nested) tl_body_unit = d;

    tc_scope *fs = tc_scope_new(cc->scratch, cc->scope); fs->fn_boundary = 1;
    bind_generics(cc, fs, d->generics, d->ngenerics);
    for (int i = 0; i < d->nparams; i++) {
        tc_param *pm = &d->params[i];
        if (!pm->name) continue;
        tc_sym *y = tc_scope_add(fs, TC_SYM_PARAM, pm->name, pm->namelen, NULL);
        y->flow_origin = pm;
        y->type = pm->type ? tc_lower_type_scoped(cc->sem, fs, pm->type) : P(cc, TCS_ANY);
        y->fixed = !pm->is_mut;   /* the infer walk stamps body exprs — its diags must match check_fn's */
    }

    tc_scope *save = cc->scope;
    tc_sem *acc;
    void *sc_yl = cc->yield_lub, *sc_yl_e = cc->yield_empty; cc->yield_lub = NULL; cc->yield_empty = NULL;   /* isolate yield-type inference per fn (TCE042) */
    int sav_cfn3 = cc->in_cfn; cc->in_cfn = d->is_cfn;   /* the infer walk sees yields too */
    void *sav_ci3 = cc->coro_input; cc->coro_input = d->is_cfn ? cfn_inputs(cc, d, fs) : NULL;
    void *sav_decl = cc->cur_decl; cc->cur_decl = d;     /* the walk stamps the body: operators on the fn's T judge by ITS bounds and constraints */
    void *sav_meth = cc->cur_method; cc->cur_method = NULL;   /* a free function sees no method's generics */
    void *sav_asgn = cc->asgn; int sav_nasgn = cc->nasgn, sav_cap = cc->asgn_cap, sav_cv = cc->census_valid;
    cc->asgn = NULL; cc->nasgn = cc->asgn_cap = 0; cc->census_valid = 1;
    if (d->body_block) census_stmt(cc, d->body_block); else census_expr(cc, d->body_expr);
    if (d->body_expr) {
        cc->scope = fs;
        cc->tail_node = d->body_expr;
        acc = type_of(cc, d->body_expr);
        d->ret_empty = untyped_empty(d->body_expr);
    } else if (d->body_block) {
        int sc_collecting = cc->collecting; void *sc_collected = cc->collected, *sc_clit = cc->collected_lit, *sc_clit_e = cc->collected_empty;
        cc->collecting = 1; cc->collected = NULL; cc->collected_lit = NULL; cc->collected_empty = NULL;
        check_block_in(cc, d->body_block, fs, NULL);           /* ret=NULL: no TCE30001 here */
        acc = d->is_cfn && cc->yield_lub ? cfn_result(cc) : cc->collected ? cc->collected->type : P(cc, TCS_VOID);
        d->ret_empty = untyped_empty(d->is_cfn && cc->yield_lub ? cc->yield_empty : cc->collected ? cc->collected_empty : NULL);
        cc->collecting = sc_collecting; cc->collected = sc_collected; cc->collected_lit = sc_clit; cc->collected_empty = sc_clit_e;
    } else {
        acc = P(cc, TCS_VOID);                                 /* prototype: no body */
    }
    cc->scope = save;
    cc->yield_lub = sc_yl; cc->yield_empty = sc_yl_e;
    cc->in_cfn = sav_cfn3; cc->coro_input = sav_ci3;
    cc->cur_decl = sav_decl; cc->cur_method = sav_meth;
    free(cc->asgn); cc->asgn = sav_asgn; cc->nasgn = sav_nasgn; cc->asgn_cap = sav_cap; cc->census_valid = sav_cv;
    if (tl_ninfer > 0) tl_ninfer--;

    if (!acc || acc->kind == TCS_NEVER) acc = P(cc, TCS_ANY);  /* unbreakable cycle / no base */
    if (d->ret_const) acc = tc_sem_const(cc->sem, acc);
    if (d->ret_empty) acc = P(cc, TCS_ERROR);                /* spec 3.4.4: an untyped empty result has no type */
    d->sem_ret = acc;
    tl_body_unit = sav_unit;
    tl_provisional = 0;                              /* the real return is memoized — stamping may resume */
    prov_unstamp(prov_mark);
    return acc;
}

/* Find a `Self` type reference anywhere within `t` (returns it, or NULL).
 * `Self` is only legal inside a class/interface/impl. */
tc_type *find_self_type(tc_type *t, int depth) {
    if (!t || depth > 32) return NULL;
    if (t->kind == TC_T_NAME && t->namelen == 4 && memcmp(t->name, "Self", 4) == 0) return t;
    tc_type *r;
    if ((r = find_self_type(t->of, depth + 1))) return r;
    if ((r = find_self_type(t->ret, depth + 1))) return r;
    for (int i = 0; i < t->nlist; i++)  if ((r = find_self_type(t->list[i], depth + 1)))  return r;
    for (int i = 0; i < t->ngargs; i++) if ((r = find_self_type(t->gargs[i], depth + 1))) return r;
    for (int i = 0; i < t->nfields; i++) if ((r = find_self_type(t->fields[i].type, depth + 1))) return r;
    for (int i = 0; i < t->nctors; i++)
        for (int j = 0; j < t->ctors[i].nparams; j++)
            if ((r = find_self_type(t->ctors[i].params[j].type, depth + 1))) return r;
    return NULL;
}

static int class_instance_attr(tc_decl *cd, const char *name, int len) {
    tc_type *t = cd && cd->aliased ? cd->aliased : NULL;
    for (int i = 0; t && i < t->nattrs; i++)
        if (!t->attrs[i].is_static && name_eq(t->attrs[i].name, t->attrs[i].namelen, name, len)) return 1;
    return 0;
}

/* What a default value names that exists only during a call: 1 another parameter, 2 `this` (or a
 * bare attribute), 3 a local of an enclosing function; 0 nothing. */
static int default_call_state(tc_expr *e, tc_param *params, int n, tc_scope *parent, tc_decl *clsdecl) {
    if (!e) return 0;
    if (e->kind == TC_E_THIS) return 2;
    if (e->kind == TC_E_IDENT) {
        for (int i = 0; i < n; i++)
            if (params[i].name && name_eq(params[i].name, params[i].namelen, e->name, e->namelen)) return 1;
        tc_sym *s = parent ? tc_scope_lookup(parent, e->name, e->namelen) : NULL;
        if (s && (s->kind == TC_SYM_PARAM || (s->kind == TC_SYM_VAR && s->flow_origin))) return 3;
        if (!s && class_instance_attr(clsdecl, e->name, e->namelen)) return 2;
    }
    int r;
    if ((r = default_call_state(e->a, params, n, parent, clsdecl)) ||
        (r = default_call_state(e->b, params, n, parent, clsdecl)) ||
        (r = default_call_state(e->c, params, n, parent, clsdecl))) return r;
    for (int i = 0; i < e->nlist; i++) if ((r = default_call_state(e->list[i], params, n, parent, clsdecl))) return r;
    for (int i = 0; i < e->ncases; i++)
        if ((r = default_call_state(e->cases[i].guard, params, n, parent, clsdecl)) ||
            (r = default_call_state(e->cases[i].body, params, n, parent, clsdecl))) return r;
    return 0;
}

/* The parameter list of a function or method body: every parameter has a type or a default
 * (TCE05003), defaults come last (TCE05007; a `[]=` keeps its value parameter last, after any
 * defaulted index), fit their parameter (TCE05008) and name nothing that exists only during a call
 * (TCE05009). `fs` holds the parameters, `parent` is the scope around them. */
static void check_params(tc_check *cc, tc_param *params, int n, tc_scope *fs, tc_scope *parent, tc_decl *clsdecl,
                         uint32_t line, uint32_t col, int value_last) {
    int seen_default = 0, rp, rk;
    int has_rest = rest_group_of(params, n, &rp, &rk);   /* a rest declaration's defaults are refused as such (TCE05033) */
    for (int i = 0; i < n; i++) {
        tc_param *pm = &params[i];
        if (!pm->type && !pm->def)
            diag_at(cc, line, col, TC_RULE_FUNCTION_UNTYPED_PARAMETER, "parameter '%.*s' has no type: write one, or give it a default value",
                    pm->namelen, pm->name ? pm->name : "");
        if (!pm->def) {
            if (seen_default && !has_rest && !(value_last && i == n - 1))
                diag_at(cc, line, col, TC_RULE_FUNCTION_REQUIRED_AFTER_DEFAULT, "a required parameter cannot follow a defaulted one");
            continue;
        }
        seen_default = 1;
        if (has_rest) continue;
        if (pm->type) {
            tc_sem *pt = tc_lower_type_scoped(cc->sem, fs, pm->type);
            if (pt->kind == TCS_FUNCTION && pm->def->kind == TC_E_LAMBDA) cc->lam_expected = pt;
            fn_value_context(cc, pm->def, pt);
            if (pt->kind != TCS_ANY && !assignable_ctx(cc, pm->def, type_of(cc, pm->def), pt))
                diag(cc, pm->def, TC_RULE_FUNCTION_DEFAULT_TYPE_MISMATCH, "default value not assignable to the parameter type");
        }
        switch (default_call_state(pm->def, params, n, parent, clsdecl)) {
            case 1: diag(cc, pm->def, TC_RULE_FUNCTION_DEFAULT_REFERENCES_LOCAL, "a default value cannot reference another parameter"); break;
            case 2: diag(cc, pm->def, TC_RULE_FUNCTION_DEFAULT_REFERENCES_LOCAL, "a default value cannot reference 'this': it exists only during a call"); break;
            case 3: diag(cc, pm->def, TC_RULE_FUNCTION_DEFAULT_REFERENCES_LOCAL, "a default value cannot reference a local of an enclosing function: it exists only during a call"); break;
            default: break;
        }
    }
}

/* A parameter name given twice in one signature → TCE05006. */
void check_dup_params(tc_check *cc, tc_param *params, int n, uint32_t line, uint32_t col) {
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++)
            if (params[i].name && params[j].name &&
                name_eq(params[i].name, params[i].namelen, params[j].name, params[j].namelen)) {
                diag_at(cc, line, col, TC_RULE_FUNCTION_DUPLICATE_PARAMETER, "duplicate parameter '%.*s'", params[j].namelen, params[j].name);
                break;
            }
}
