/**
 * tc_chk_call.c - The call rule: which callee `f(args)` names (a bare static, a primitive conversion, a variant
 * constructor, an overload set, a value), then applying it — arity and argument types, generic argument
 * inference and substitution, the stamp codegen reads, and the checks that depend on the result type.
 */
#include "tc_chk.h"
#include <limits.h>

/* a parameter's type: its annotation, else inferred from its default value, else any */
tc_sem *param_type(tc_check *cc, tc_param *pm) {
    if (pm->type) return tc_lower_type_scoped(cc->sem, cc->scope, pm->type);
    if (pm->def)  return type_of(cc, pm->def);
    return P(cc, TCS_ANY);
}

int rest_group_of(const tc_param *ps, int np, int *P, int *K) {
    int p = -1, k = 0;
    for (int i = 0; i < np; i++)
        if (ps[i].rest) { if (p < 0) p = i; if (p + k == i) k++; }
    if (p < 0) return 0;
    *P = p; *K = k;
    return 1;
}

/* A call of a declaration with a rest group (spec 2.5.2.1): with P fixed parameters before the group,
 * S after it and K components, N arguments need N >= P + S and (N - P - S) a multiple of K. The first
 * P and the last S bind to the fixed parameters; the middle ones are regrouped into K array literals,
 * one per component, so the call goes on as an ordinary one. `trailing` parameters of the declaration
 * stand outside this argument list (a setter's value). A count that does not fit is reported here
 * alone (rest_k = -1): the later arity checks stay quiet. */
void rest_rewrite_call(tc_check *cc, tc_expr *e, const tc_param *ps, int np, int trailing, const char *nm, int nl) {
    int P, K;
    if (e->rest_done || !rest_group_of(ps, np, &P, &K)) return;
    e->rest_done = 1;
    int S = np - P - K - trailing, N = e->nlist;
    if (S < 0) S = 0;
    if (N < P + S || (N - P - S) % K != 0) {
        diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "'%.*s' takes %d fixed argument(s) and complete groups of %d: %d argument(s) do not fit",
             nl, nm, P + S, K, N);
        e->rest_k = -1;
        return;
    }
    int G = (N - P - S) / K;
    tc_expr **list = tc_arena_alloc(cc->scratch, sizeof(tc_expr *) * (size_t)(P + K + S));
    for (int i = 0; i < P; i++) list[i] = e->list[i];
    for (int j = 0; j < K; j++) {
        tc_expr *arr = tc_arena_alloc(cc->scratch, sizeof(tc_expr)); memset(arr, 0, sizeof *arr);
        tc_expr *first = G > 0 ? e->list[P + j] : NULL;
        arr->kind = TC_E_ARRAY;
        arr->line = first ? first->line : e->line; arr->col = first ? first->col : e->col;
        arr->nlist = G;
        arr->list = G ? tc_arena_alloc(cc->scratch, sizeof(tc_expr *) * (size_t)G) : NULL;
        for (int g = 0; g < G; g++) arr->list[g] = e->list[P + g * K + j];
        arr->rest_comp = j + 1; arr->rest_k = K; arr->rest_group = list + P;
        list[P + j] = arr;
    }
    for (int i = 0; i < S; i++) list[P + K + i] = e->list[N - S + i];
    e->list = list; e->nlist = P + K + S; e->rest_p = P; e->rest_k = K;
}

/* The declaration's rules for a rest group: one nonempty group (TCE05032), no default anywhere
 * (TCE05033), a named regular function or ordinary method only (TCE05035, `forbidden` naming the
 * context otherwise), every component typed (TCE05003). */
void check_rest_decl(tc_check *cc, uint32_t line, uint32_t col, const tc_param *ps, int np, int rest_bad, const char *forbidden) {
    int P, K;
    if (rest_bad)
        diag_at(cc, line, col, TC_RULE_FUNCTION_REST_SHAPE, rest_bad == 1 ? "a rest group has at least one component" : "a declaration has one rest group");
    if (!rest_group_of(ps, np, &P, &K)) return;
    if (forbidden) { diag_at(cc, line, col, TC_RULE_FUNCTION_REST_CONTEXT, "%s cannot declare a rest group", forbidden); return; }
    for (int i = 0; i < np; i++)
        if (ps[i].def) { diag_at(cc, line, col, TC_RULE_FUNCTION_REST_DEFAULT, "a declaration with a rest group has no default values"); break; }
}

/* The method `nm` of a type declaration's own body, or NULL. */
static tc_method *type_method_named(tc_decl *d, const char *nm, int nl) {
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return NULL;
    for (int i = 0; i < d->aliased->nmethods; i++)
        if (tc_method_answers_to(&d->aliased->methods[i], nm, nl)) return &d->aliased->methods[i];
    return NULL;
}

/* The declaration `f(args)` names, when it has a rest group, and the regrouping of the arguments: a
 * function by name (`f`, `Ns.f`), a method of the receiver (`recv.m`, `C.m`, a struct prototype's),
 * or the `()` of a class value. A spread argument is refused first (TCE05036). */
static void rest_rewrite_shapes(tc_check *cc, tc_expr *e) {
    if (e->rest_done || !e->a) return;
    for (int i = 0; i < e->nlist; i++)
        if (e->list[i] && e->list[i]->kind == TC_E_UNARY && e->list[i]->op == TC_TOK_ELLIPSIS) {
            diag(cc, e->list[i], TC_RULE_FUNCTION_REST_SPREAD, "a call has no spread: write the arguments one by one");
            type_of(cc, e->list[i]->a);
            if (!e->spread_dropped) e->spread_dropped = e->list[i]->a;
            for (int k = i + 1; k < e->nlist; k++) e->list[k - 1] = e->list[k];
            e->nlist--; i--;
        }
    tc_method *me = NULL;
    if (e->a->kind == TC_E_IDENT && cc->scope) {
        tc_sym *s = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        if (s && s->kind == TC_SYM_FN) {
            tc_decl *d = s->decl ? s->decl : s->noverloads == 1 ? s->overloads[0] : NULL;
            if (d && d->kind == TC_D_FN && !d->rest_bad) rest_rewrite_call(cc, e, d->params, d->nparams, 0, d->name, d->namelen);
            return;
        }
        if (s && s->kind == TC_SYM_TYPE) return;
        if (!s && cc->this_type && ((tc_sem *)cc->this_type)->kind == TCS_NOMINAL) {   /* a bare static method of the enclosing class */
            me = type_method_named((tc_decl *)((tc_sem *)cc->this_type)->decl, e->a->name, e->a->namelen);
            if (me && !me->rest_bad) rest_rewrite_call(cc, e, me->params, me->nparams, 0, me->name, me->namelen);
            return;
        }
    } else if (e->a->kind == TC_E_MEMBER && e->a->a) {
        tc_decl *nfd = namespace_fn_decl(cc, e->a);
        if (nfd) { if (nfd->kind == TC_D_FN && !nfd->rest_bad) rest_rewrite_call(cc, e, nfd->params, nfd->nparams, 0, nfd->name, nfd->namelen); return; }
        if (e->a->a->kind == TC_E_IDENT && cc->scope) {
            tc_sym *s = tc_scope_lookup(cc->scope, e->a->a->name, e->a->a->namelen);
            if (s && s->kind == TC_SYM_NAMESPACE) return;
            if (s && s->kind == TC_SYM_TYPE) {                /* `C.m(args)`: a static method */
                me = type_method_named(s->decl, e->a->name, e->a->namelen);
                if (me && !me->rest_bad) rest_rewrite_call(cc, e, me->params, me->nparams, 0, me->name, me->namelen);
                return;
            }
        }
        tc_sem *rs = type_of(cc, e->a->a);
        if (rs && rs->kind == TCS_NULLABLE) rs = rs->elem;
        if (rs && rs->kind == TCS_NAMED && scope_param_in(cc, rs, 0)) rs = bound_receiver(cc, rs, e->a->name, e->a->namelen);
        if (rs && rs->kind == TCS_NOMINAL) me = resolve_recv_method(rs, e->a->name, e->a->namelen);
        else if (rs && rs->kind == TCS_STRUCT && rs->name && rs->namelen) me = proto_method_decl(cc, rs, e->a->name, e->a->namelen, -1);
        if (me && !me->rest_bad) rest_rewrite_call(cc, e, me->params, me->nparams, 0, me->name, me->namelen);
        return;
    }
    tc_sem *fs = type_of(cc, e->a);                       /* a value with a `()` operator */
    if (fs && fs->kind == TCS_NULLABLE) fs = fs->elem;
    if (fs && fs->kind == TCS_NAMED && scope_param_in(cc, fs, 0)) fs = bound_receiver(cc, fs, "()", 2);
    if (fs && fs->kind == TCS_NOMINAL) me = resolve_recv_method(fs, "()", 2);
    else if (fs && fs->kind == TCS_STRUCT && fs->name && fs->namelen) me = proto_method_decl(cc, fs, "()", 2, -1);
    if (me && !me->rest_bad) rest_rewrite_call(cc, e, me->params, me->nparams, 0, "()", 2);
}

/* number of required (non-defaulted) leading params */
static int required_params(tc_decl *d) {
    int req = 0;
    for (int i = 0; i < d->nparams; i++) if (!d->params[i].def) req++;
    return req;
}

/* One shape of `f(args)`: a BARE name that resolves to a STATIC METHOD of the enclosing class
 * (`f(x)` written inside `class C` where `C.f` is static). The method is stamped on `e` for codegen,
 * which lowers it like `C.f(x)`. */
static int call_enclosing_static(tc_check *cc, tc_expr *e, tc_sem **at, int na, tc_sem **rp) {
    (void)at; (void)na;
    if (e->a && e->a->kind == TC_E_IDENT && cc->this_type &&     /* spec 3.1.17: a static method is called through the class name */
        cc->scope && !tc_scope_lookup(cc->scope, e->a->name, e->a->namelen) &&
        ((tc_sem *)cc->this_type)->kind == TCS_NOMINAL) {
        tc_decl *cd = (tc_decl *)((tc_sem *)cc->this_type)->decl;
        if (cd && cd->kind == TC_D_TYPE && cd->aliased)
            for (int mi = 0; mi < cd->aliased->nmethods; mi++) {
                tc_method *sm = &cd->aliased->methods[mi];
                if (!sm->is_static || !tc_method_answers_to(sm, e->a->name, e->a->namelen)) continue;
                int bl = 0; const char *bn = tc_decl_basename(cd, &bl);
                diag(cc, e->a, TC_RULE_CLASS_BARE_MEMBER, "'%.*s' is a static member of '%.*s': write '%.*s.%.*s'",
                     e->a->namelen, e->a->name, bl, bn, bl, bn, e->a->namelen, e->a->name);
                (*rp) = P(cc, TCS_ERROR);
                return 1;
            }
    }
    return 0;
}

/* One shape of `f(args)`: a primitive conversion — `string(x)`, `int(x)`, `uint(x)`, `byte(x)`,
 * `f32(x)`, `f64(x)`, `bool(x)` — unless a function of that name shadows it. */
static int call_prim_ctor(tc_check *cc, tc_expr *e, tc_sem **at, int na, tc_sem **rp) {
    if (e->a && e->a->kind == TC_E_IDENT) {     /* `string(x)`/`uint(x)`… primitive conversion */
        tc_sem_kind pk;
        if (prim_ctor_kind(e->a->name, e->a->namelen, &pk) && pk == TCS_STRING &&  /* only `string(x)`; the rest use `as` */
            !(cc->scope && tc_scope_lookup(cc->scope, e->a->name, e->a->namelen))) {  /* not shadowed by a fn */
            if (pk == TCS_STRING && na == 1 &&     /* `string(x)`: primitives and `byte[]` are convertible */
                at[0]->kind >= TCS_NULLABLE && at[0]->kind != TCS_NAMED &&
                !(at[0]->kind == TCS_ARRAY && at[0]->elem && at[0]->elem->kind == TCS_BYTE))
                diag(cc, e, TC_RULE_STRING_INVALID_ARGUMENT, "invalid argument to 'string': not convertible");
            (*rp) = P(cc, pk); return 1;
        }
    }
    return 0;
}

/* a value of builtin type `b` (process, channel, sender, receiver), or one whose type is unknown */
int sem_is_builtin(tc_sem *s, const tc_decl *b) {
    if (!s || s->kind == TCS_ERROR || s->kind == TCS_ANY) return 1;
    return s->kind == TCS_NOMINAL && s->decl == b;
}

/* a class instance: a heap object (or an unknown type, already reported) */
static int sem_is_class(tc_sem *s) {
    if (!s || s->kind == TCS_ERROR || s->kind == TCS_ANY) return 1;
    const tc_decl *d = s->kind == TCS_NOMINAL ? (const tc_decl *)s->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_CLASS;
}

/* `process.pid()` → uint; `process.yield()` → void (static builtins) */
static int call_process_builtin(tc_check *cc, tc_expr *e, tc_sem **rp) {
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a && e->a->a->kind == TC_E_IDENT &&
        e->a->a->namelen == 7 && memcmp(e->a->a->name, "process", 7) == 0 &&
        !(cc->scope && tc_scope_lookup(cc->scope, "process", 7))) {
        if (name_eq(e->a->name, e->a->namelen, "pid", 3)) { (*rp) = P(cc, TCS_UINT); return 1; }
        if (name_eq(e->a->name, e->a->namelen, "yield", 5)) { (*rp) = P(cc, TCS_VOID); return 1; }
        if (name_eq(e->a->name, e->a->namelen, "awaitAll", 8)) {
            tc_sem *ret = P(cc, TCS_ERROR);
            tc_sem *hs = e->nlist == 1 ? tc_sem_unqual(cc->sem, type_of(cc, e->list[0])) : NULL;
            tc_sem *h = hs && hs->kind == TCS_ARRAY ? tc_sem_unqual(cc->sem, hs->elem) : NULL;
            if (tc_in_when_body(cc))
                diag(cc, e, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: 'awaitAll' waits for the processes");
            if (e->nlist != 1)
                diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "function call argument count mismatch: expected 1, got %d", e->nlist);
            else if (h && h->kind == TCS_NOMINAL && h->decl == &tc_b_process && h->nmembers == 1) {
                const tc_sem *res = tc_sem_unqual(cc->sem, h->members[0]);
                if (res->kind == TCS_NOMINAL && (res->decl == &tc_b_process || res->decl == &tc_b_channel || res->decl == &tc_b_sender ||
                                                 res->decl == &tc_b_receiver || res->decl == &tc_b_inbox))
                    diag(cc, e->list[0], TC_RULE_TYPE_MISMATCH, "'process.awaitAll' takes no process whose result is a process or channel handle: "
                         "one that did not end with Ok would leave no handle in its slot - give the result a nullable type");
                tc_sem *one = builtin_proto_member(cc, "process", 7, "await", 5, h->members[0])->elem;
                tc_sem *all[2] = { tc_sem_array(cc->sem, one->members[0]), tc_sem_array(cc->sem, one->members[1]) };
                ret = tc_sem_tuple(cc->sem, all, 2);
            } else if (hs->kind != TCS_ERROR && hs->kind != TCS_ANY)
                diag(cc, e->list[0], TC_RULE_TYPE_MISMATCH, "argument 1 not assignable to the parameter type: 'process.awaitAll' takes an array of process handles");
            (*rp) = ret; return 1;
        }
        /* the VM reads these operands as a receiver, a function and a heap object: anything
         * else would be read as one */
        if (in_std_shared(cc) && name_eq(e->a->name, e->a->namelen, "sharedSpawn", 11)) {   /* `process.sharedSpawn(rx, th)`: the owner */
            tc_sem *ret = P(cc, TCS_ERROR);
            if (e->nlist != 2)
                diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "function call argument count mismatch: expected 2, got %d", e->nlist);
            else if (!sem_is_builtin(type_of(cc, e->list[0]), &tc_b_inbox))
                diag(cc, e->list[0], TC_RULE_TYPE_MISMATCH, "argument 1 not assignable to the parameter type: 'process.sharedSpawn' takes an inbox");
            else {
                tc_sem *th = type_of(cc, e->list[1]);
                if (!th || th->kind != TCS_FUNCTION || !th->elem)
                    diag(cc, e->list[1], TC_RULE_TYPE_MISMATCH, "argument 2 not assignable to the parameter type: 'process.sharedSpawn' takes a function");
                else ret = builtin_nom(cc, &tc_b_process, "process", 7, &th->elem, 1);
            }
            (*rp) = ret; return 1;
        }
        if (in_std_shared(cc) && name_eq(e->a->name, e->a->namelen, "closeOnDrop", 11)) {   /* `process.closeOnDrop(obj, ch)` */
            if (e->nlist != 2)
                diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "function call argument count mismatch: expected 2, got %d", e->nlist);
            else if (!sem_is_class(type_of(cc, e->list[0])))
                diag(cc, e->list[0], TC_RULE_TYPE_MISMATCH, "argument 1 not assignable to the parameter type: 'process.closeOnDrop' takes an object");
            else {
                tc_sem *ct = type_of(cc, e->list[1]);
                if (!sem_is_builtin(ct, &tc_b_channel) && !sem_is_builtin(ct, &tc_b_sender) && !sem_is_builtin(ct, &tc_b_receiver))
                    diag(cc, e->list[1], TC_RULE_TYPE_MISMATCH, "argument 2 not assignable to the parameter type: 'process.closeOnDrop' takes a channel");
            }
            (*rp) = P(cc, TCS_VOID); return 1;
        }
    }
    return 0;
}

typedef struct ctor_alias_step {
    tc_decl *decl;
    tc_sem **args;
    struct ctor_alias_step *previous;
} ctor_alias_step;

static tc_decl *ctor_alias_target(tc_scope *scope, tc_type *name) {
    int end = 0;
    while (end < name->namelen && name->name[end] != '.') end++;
    tc_sym *sym = tc_scope_lookup(scope, name->name, end);
    if (!sym || (sym->kind != TC_SYM_TYPE && sym->kind != TC_SYM_NAMESPACE)) return NULL;
    tc_decl *decl = sym->decl;
    while (decl && end < name->namelen) {
        if (decl->kind != TC_D_NAMESPACE) return NULL;
        int start = ++end;
        while (end < name->namelen && name->name[end] != '.') end++;
        decl = tc_namespace_child(decl, name->name + start, end - start, NULL);
    }
    return decl && decl->kind == TC_D_TYPE ? decl : NULL;
}

/* Keep each alias's home and original formal arguments while following its variant target. */
static ctor_alias_step *ctor_variant_target(tc_check *cc, tc_decl *spelling) {
    if (!spelling->aliased || (spelling->aliased->kind != TC_T_NAME && spelling->aliased->kind != TC_T_VARIANT)) return NULL;
    ctor_alias_step *step = tc_arena_alloc(cc->scratch, sizeof(*step));
    step->decl = spelling; step->previous = NULL;
    step->args = tc_arena_alloc(cc->scratch, (size_t)(spelling->ngenerics + 1) * sizeof(*step->args));
    for (int g = 0; g < spelling->ngenerics; g++)
        step->args[g] = tc_sem_named(cc->sem, spelling->generics[g].name, spelling->generics[g].namelen);
    while (step->decl->aliased && step->decl->aliased->kind == TC_T_NAME) {
        tc_decl *owner = step->decl;
        tc_type *body = owner->aliased;
        const char *previous = enter_decl_src(cc, owner);
        tc_scope *scope = tc_scope_new(cc->scratch, decl_home_scope(cc, owner));
        tc_gbind *bindings = tc_arena_alloc(cc->scratch, (size_t)(owner->ngenerics + 1) * sizeof(*bindings));
        for (int g = 0; g < owner->ngenerics; g++) {
            bindings[g] = (tc_gbind){owner->generics[g].name, owner->generics[g].namelen, step->args[g]};
            tc_scope_add(scope, TC_SYM_GENERIC, bindings[g].name, bindings[g].len, NULL);
        }
        tc_decl *target = ctor_alias_target(scope, body);
        if (!target || body->ngargs != target->ngenerics) { leave_decl_src(cc, previous); return NULL; }
        for (ctor_alias_step *seen = step; seen; seen = seen->previous)
            if (seen->decl == target) { leave_decl_src(cc, previous); return NULL; }
        ctor_alias_step *next = tc_arena_alloc(cc->scratch, sizeof(*next));
        next->decl = target; next->previous = step;
        next->args = tc_arena_alloc(cc->scratch, (size_t)(target->ngenerics + 1) * sizeof(*next->args));
        for (int g = 0; g < target->ngenerics; g++)
            next->args[g] = tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, scope, body->gargs[g]),
                                   bindings, owner->ngenerics);
        leave_decl_src(cc, previous);
        step = next;
    }
    return step->decl->aliased && step->decl->aliased->kind == TC_T_VARIANT ? step : NULL;
}

/* A constructor's type path must resolve as declarations, never as a value or function. */
static tc_decl *ctor_type_path(tc_check *cc, tc_expr *path) {
    if (!path || path->ntlist) return NULL;
    if (path->kind == TC_E_IDENT) {
        tc_sym *symbol = tc_scope_lookup(cc->scope, path->name, path->namelen);
        return symbol && (symbol->kind == TC_SYM_TYPE || symbol->kind == TC_SYM_NAMESPACE)
            ? symbol->decl : NULL;
    }
    if (path->kind != TC_E_MEMBER) return NULL;
    tc_decl *parent = ctor_type_path(cc, path->a);
    return parent && parent->kind == TC_D_NAMESPACE
        ? tc_namespace_child(parent, path->name, path->namelen, NULL) : NULL;
}

/* Context may fill a fresh constructor's free alias arguments, never its explicit or fixed ones. */
int variant_constructor_contextual(tc_check *cc, tc_expr *e, tc_sem *actual, tc_sem *expected) {
    if (!e || e->kind != TC_E_CALL || e->ntlist || !e->a || e->a->kind != TC_E_MEMBER ||
        !actual || actual->kind != TCS_NOMINAL || !actual->ctor) return 0;
    tc_decl *spelling = ctor_type_path(cc, e->a->a);
    if (!spelling || spelling->kind != TC_D_TYPE) return 0;
    ctor_alias_step *target = ctor_variant_target(cc, spelling);
    if (!target || target->decl != actual->decl ||
        !name_eq(e->a->name, e->a->namelen, actual->ctor, actual->ctorlen)) return 0;
    if (!expected) return 1;
    if (expected->decl != actual->decl || expected->nmembers != target->decl->ngenerics ||
        (expected->ctor && !name_eq(expected->ctor, expected->ctorlen, actual->ctor, actual->ctorlen))) return 0;
    int nb = spelling->ngenerics;
    tc_gbind *bindings = tc_arena_alloc(cc->scratch, ((size_t)nb + 1) * sizeof(*bindings));
    for (int g = 0; g < nb; g++)
        bindings[g] = (tc_gbind){spelling->generics[g].name, spelling->generics[g].namelen, NULL};
    for (int g = 0; g < expected->nmembers; g++) {
        tc_unify(target->args[g], expected->members[g], bindings, nb);
        tc_unify_symbolic(target->args[g], expected->members[g], bindings, nb);
    }
    for (int g = 0; g < expected->nmembers; g++) {
        tc_sem *argument = tc_subst(cc->sem, target->args[g], bindings, nb);
        if (!prove_type_ctx(cc, argument, expected->members[g], TC_REL_IDENTITY)) return 0;
    }
    for (ctor_alias_step *step = target; step; step = step->previous) {
        int count = step->decl->ngenerics;
        tc_sem **args = tc_arena_alloc(cc->scratch, ((size_t)count + 1) * sizeof(*args));
        for (int g = 0; g < count; g++) args[g] = tc_subst(cc->sem, step->args[g], bindings, nb);
        tc_sem *instance = tc_sem_nominal_g(cc->sem, step->decl, step->decl->name, step->decl->namelen, args, count);
        int valid = type_args_satisfy_bounds(cc, instance);
        if (!valid) return 0;
    }
    return 1;
}

static void ctor_infer_candidates(tc_check *cc, tc_expr *e, tc_sem **params,
                                  tc_sem **actual, int count, tc_gbind *binds, int nb) {
    if (!nb || e->ntlist) return;
    if (count <= 1) {
        if (count) {
            tc_unify(params[0], actual[0], binds, nb);
            unify_struct_literal(cc, params[0], actual[0], binds, nb);
            tc_unify_symbolic(params[0], actual[0], binds, nb);
        }
        return;
    }
    tc_gbind *witness = tc_arena_alloc(cc->scratch, ((size_t)nb + 1) * sizeof(*witness));
    unsigned char **unused = NULL;
    if (count > 2) {
        unused = tc_arena_alloc(cc->scratch, (size_t)nb * sizeof(*unused));
        memset(unused, 0, (size_t)nb * sizeof(*unused));
    }
    unsigned char *pinned = tc_arena_alloc(cc->scratch, (size_t)nb + 1);
    memset(pinned, 0, (size_t)nb + 1);
    for (int g = 0; g < nb; g++) pinned[g] = binds[g].type != NULL;
    for (int pi = 0; pi < count; pi++) {
        for (int g = 0; g < nb; g++) witness[g] = (tc_gbind){binds[g].name, binds[g].len, NULL};
        tc_unify(params[pi], actual[pi], witness, nb);
        unify_struct_literal(cc, params[pi], actual[pi], witness, nb);
        tc_unify_symbolic(params[pi], actual[pi], witness, nb);
        for (int g = 0; g < nb; g++) {
            tc_sem *candidate = witness[g].type;
            if (!candidate || g < e->ntlist) continue;
            int direct = params[pi]->kind == TCS_NAMED &&
                name_eq(params[pi]->name, params[pi]->namelen, binds[g].name, binds[g].len);
            int flexible = direct || variant_constructor_contextual(cc, e->list[pi], actual[pi], NULL);
            if (!binds[g].type || (!flexible && !pinned[g])) binds[g].type = candidate;
            else if (flexible && !pinned[g]) {
                tc_sem *common = join_more_types(cc, binds[g].type, candidate, unused ? &unused[g] : NULL, NULL);
                if (common->kind != TCS_ERROR) binds[g].type = common;
            }
            if (!flexible) pinned[g] = 1;
        }
    }
}

/* Finalize the original spelling's bindings before validating canonical variant payloads. */
static int call_variant_ctor(tc_check *cc, tc_expr *e, tc_sem **at, int na, tc_sem **rp) {
    if (!e->a || e->a->kind != TC_E_MEMBER || !e->a->a) return 0;
    tc_sem *recv = type_of(cc, e->a->a);
    tc_decl *spelling = recv->kind == TCS_NOMINAL ? (tc_decl *)recv->decl : NULL;
    if (!spelling || spelling->kind != TC_D_TYPE) return 0;
    ctor_alias_step *target = ctor_variant_target(cc, spelling);
    if (!target) return 0;
    tc_decl *vd = target->decl;
    tc_type *vb = vd->aliased;
    for (int ci = 0; ci < vb->nctors; ci++) {
        tc_vctor *ct = &vb->ctors[ci];
        if (!name_eq(ct->name, ct->namelen, e->a->name, e->a->namelen)) continue;
        if ((e->ntlist > 0 || e->a->a->ntlist > 0) && spelling->ngenerics == 0) {
            diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: its constructors take no type arguments", spelling->namelen, spelling->name);
            *rp = P(cc, TCS_ERROR);
            return 1;
        }
        if (e->ntlist > 0 && e->ntlist != spelling->ngenerics) {
            diag(cc, e, TC_RULE_GENERIC_ARGUMENT_COUNT, "constructor expects %d generic argument(s), got %d", spelling->ngenerics, e->ntlist);
            *rp = P(cc, TCS_ERROR);
            return 1;
        }
        if (na != ct->nparams)
            diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "variant constructor '%.*s' expects %d argument(s), got %d",
                 ct->namelen, ct->name, ct->nparams, na);
        int nb = spelling->ngenerics;
        tc_gbind local_b[16], *binds = nb <= 16 ? local_b : tc_arena_alloc(cc->scratch, (size_t)nb * sizeof(*binds));
        tc_sem *local_args[16], **args = vd->ngenerics <= 16 ? local_args :
            tc_arena_alloc(cc->scratch, (size_t)vd->ngenerics * sizeof(*args));
        tc_sem *local_params[16], **params = ct->nparams <= 16 ? local_params :
            tc_arena_alloc(cc->scratch, (size_t)ct->nparams * sizeof(*params));
        for (int g = 0; g < nb; g++) {
            binds[g].name = spelling->generics[g].name; binds[g].len = spelling->generics[g].namelen;
            tc_expr *given = e->ntlist ? e : e->a->a;
            binds[g].type = g < given->ntlist ? tc_lower_type_scoped(cc->sem, cc->scope, given->tlist[g]) : NULL;
        }
        const char *previous = enter_decl_src(cc, vd);
        tc_scope *scope = tc_scope_new(cc->scratch, decl_home_scope(cc, vd));
        tc_gbind *canonical = tc_arena_alloc(cc->scratch, (size_t)(vd->ngenerics + 1) * sizeof(*canonical));
        for (int g = 0; g < vd->ngenerics; g++) {
            canonical[g] = (tc_gbind){vd->generics[g].name, vd->generics[g].namelen, target->args[g]};
            tc_scope_add(scope, TC_SYM_GENERIC, canonical[g].name, canonical[g].len, NULL);
        }
        for (int pi = 0; pi < ct->nparams; pi++) {
            tc_sem *raw = ct->params[pi].type ? tc_lower_type_scoped(cc->sem, scope, ct->params[pi].type) : P(cc, TCS_ANY);
            params[pi] = tc_subst(cc->sem, raw, canonical, vd->ngenerics);
        }
        leave_decl_src(cc, previous);
        int supplied = na < ct->nparams ? na : ct->nparams;
        ctor_infer_candidates(cc, e, params, at, supplied, binds, nb);
        int unresolved = 0;
        for (int g = 0; g < nb; g++) if (!binds[g].type) {
            int present = 0;
            for (int pi = 0; pi < ct->nparams && !present; pi++)
                present = sem_mentions_named(params[pi], binds[g].name, binds[g].len, 0);
            if (present && na == ct->nparams) {
                diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer constructor type argument '%.*s'", binds[g].len, binds[g].name);
                unresolved = 1;
            }
            binds[g].type = P(cc, TCS_NEVER);
        }
        if (unresolved) { *rp = P(cc, TCS_ERROR); return 1; }
        if (na == ct->nparams) for (int pi = 0; pi < supplied; pi++) {
            tc_sem *param = tc_subst(cc->sem, params[pi], binds, nb);
            if (!assignable_ctx(cc, e->list[pi], at[pi], param))
                diag(cc, e, TC_RULE_TYPE_MISMATCH, "variant constructor '%.*s' argument %d type mismatch", ct->namelen, ct->name, pi + 1);
        }
        for (int g = 0; g < vd->ngenerics; g++) args[g] = tc_subst(cc->sem, target->args[g], binds, nb);
        *rp = tc_sem_vctor(cc->sem, vd, vd->name, vd->namelen, args, vd->ngenerics, ct->name, ct->namelen);
        for (ctor_alias_step *step = target; step; step = step->previous) {
            int count = step->decl->ngenerics;
            tc_sem **bound_args = tc_arena_alloc(cc->scratch, (size_t)(count + 1) * sizeof(*bound_args));
            for (int g = 0; g < count; g++) bound_args[g] = tc_subst(cc->sem, step->args[g], binds, nb);
            tc_sem *instance = tc_sem_nominal_g(cc->sem, step->decl, step->decl->name, step->decl->namelen, bound_args, count);
            int satisfied = type_args_satisfy_bounds(cc, instance);
            if (!satisfied) { diag(cc, e, TC_RULE_GENERIC_BOUND_NOT_SATISFIED, "type argument does not satisfy constraint"); break; }
        }
        return 1;
    }
    return 0;
}

/* Does some non-generic overload accept these argument types? Generic overloads infer their own
 * parameters and are re-checked after the pick, so they count as accepting. */
/* Does some overload accept these argument types? A generic overload (`generic[o]`) infers its own
 * parameters and is re-checked after the pick, so it counts as accepting. */
static int some_overload_accepts(tc_check *cc, tc_sem **sigs, const int *minar, const int *generic, int nc, tc_sem **at, int na) {
    for (int o = 0; o < nc; o++) {
        if (na < minar[o] || na > sigs[o]->nmembers) continue;
        if (generic && generic[o]) return 1;
        int ok = 1;
        for (int i = 0; i < na && ok; i++) ok = arg_fits(cc, NULL, at[i], sigs[o], i);
        if (ok) return 1;
    }
    return 0;
}

/* An argument typed by a type parameter of the enclosing body (`x: T`, `xs: T[]`) is settled per
 * instantiation: codegen's reresolve_overload picks the overload for each type argument. The call is
 * valid when, for EVERY type the bound admits, some overload accepts the arguments: each member of a
 * union bound (`T: int | f64` against `(int)` and `(f64)`), or the bound itself. An unbounded `T` is
 * decided per instance (tc_chk_instance.c). On failure `*miss` is the admitted type no overload
 * accepts and `*param` the parameter. */
int overload_covers_params(tc_check *cc, tc_sem **sigs, const int *minar, const int *generic, int nc,
                           tc_sem **at, int na, tc_sem **miss, tc_sem **param) {
    if (na > 64) return 1;
    tc_sem *t = NULL;
    for (int i = 0; i < na && !t; i++) t = scope_param_in(cc, at[i], 0);
    if (!t) {
        if (some_overload_accepts(cc, sigs, minar, generic, nc, at, na)) return 1;
        *param = NULL;
        return 0;
    }
    tc_sem *bound = generic_constraint(cc, t);
    if (!bound || bound == t) return 1;
    int nm = bound->kind == TCS_UNION ? bound->nmembers : 1;
    for (int m = 0; m < nm; m++) {
        tc_gbind b = { t->name, t->namelen, bound->kind == TCS_UNION ? bound->members[m] : bound };
        tc_sem *at2[64];
        for (int j = 0; j < na; j++) at2[j] = at[j] ? tc_subst(cc->sem, at[j], &b, 1) : NULL;
        if (!overload_covers_params(cc, sigs, minar, generic, nc, at2, na, miss, param)) {
            if (!*param) { *miss = b.type; *param = t; }
            return 0;
        }
    }
    return 1;
}

/* TCE09032 for a call no overload covers, named by the admitted type that fails. */
void report_uncovered(tc_check *cc, tc_expr *e, const char *nm, int nl, tc_sem *miss, tc_sem *param) {
    char mb[256]; tc_sem_to_string(miss, mb, sizeof mb);
    diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "no '%.*s' overload accepts '%s', a type that '%.*s' admits",
         nl, nm, mb, param->namelen, param->name);
}

static int has_scope_param(tc_check *cc, tc_sem **at, int na) {
    for (int i = 0; i < na; i++) if (scope_param_in(cc, at[i], 0)) return 1;
    return 0;
}

/* The cfn `f` of `coro f`, when `f` names a single declaration. */
tc_decl *coro_expr_src(tc_check *cc, tc_expr *init) {
    if (!init || init->kind != TC_E_COROUTINE || !init->a || init->a->kind != TC_E_IDENT || !cc->scope) return NULL;
    tc_sym *s = tc_scope_lookup(cc->scope, init->a->name, init->a->namelen);
    return s && s->kind == TC_SYM_FN && s->noverloads <= 1 ? s->decl ? s->decl : s->noverloads ? s->overloads[0] : NULL : NULL;
}

/* The cfn behind the instance a resume calls: `(coro f)(…)`, or a name bound once to `coro f`. */
static tc_decl *coro_instance_src(tc_check *cc, tc_expr *callee) {
    if (!callee) return NULL;
    if (callee->kind == TC_E_COROUTINE) return coro_expr_src(cc, callee);
    if (callee->kind != TC_E_IDENT || !cc->scope) return NULL;
    tc_sym *s = tc_scope_lookup(cc->scope, callee->name, callee->namelen);
    return s ? s->coro_src : NULL;
}

/* spec 2.5.10: a coroutine function is never called directly; a `spawn` of it reports TCE34021 alone */
static int direct_cfn_call(tc_check *cc, tc_expr *e, tc_decl *d) {
    if (!d->is_cfn || cc->spawn_call == (const void *)e) return 0;
    diag(cc, e, TC_RULE_COROUTINE_DIRECT_CALL, "'%.*s' is a coroutine function and is not called directly: create a coroutine with 'coro %.*s' and call that",
         d->namelen, d->name, d->namelen, d->name);
    return 1;
}

/* The operator constraints of a generic declaration at a call, once the type arguments are bound
 * (`|| expr -> R`): every constrained operator exists on the bound types (`TCE06004`), two different
 * numeric types never mix, a result naming a primitive is what the operator gives, and a result
 * naming a type parameter is inferred from the operator. Free functions and methods alike. */
static void check_call_opcons(tc_check *cc, tc_expr *e, tc_opcon *opcons, int nopcons, tc_gbind *binds, int nb) {
    for (int oc = 0; oc < nopcons; oc++) {
        tc_opcon *o = &opcons[oc];
        if (!o->expr) continue;
        if (!opcon_satisfied(cc, o->expr, binds, nb))   /* operator unmet at instantiation */
            diag(cc, e, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint not satisfied by the type argument");
        if (opcon_mixed_numeric(cc, o->expr, binds, nb))   /* `(A + B)` with int and f64: no result exists */
            diag(cc, e, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint not satisfied: two different numeric types never mix");
        if (!o->result) continue;                       /* infer R from the operator */
        tc_sem *rt = eval_opcon(cc, o->expr, binds, nb);
        tc_sem_kind rk;
        if (prim_ctor_kind(o->result, o->resultlen, &rk)) {   /* `-> bool`: the operator must give that type at the argument */
            if (rt->kind != TCS_ANY && rt->kind != rk)
                diag(cc, e, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint not satisfied: the operator does not give the declared result");
            continue;
        }
        for (int i = 0; i < nb; i++)
            if (binds[i].len == o->resultlen && memcmp(binds[i].name, o->result, (size_t)o->resultlen) == 0) {
                if (!binds[i].type) { if (rt->kind != TCS_ANY) binds[i].type = rt; }
                else if (rt->kind != TCS_ANY && binds[i].type->kind != TCS_ANY && !assignable_ctx(cc, NULL, rt, binds[i].type))   /* `(U + U) -> U` with an operator returning int */
                    diag(cc, e, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint not satisfied: the operator does not give the declared result");
                break;
            }
    }
}

/* A call of a generic function declaration `chosen_d` with the signature `chosen`: explicit `<…>`,
 * inference from the arguments, operator constraints, bounds, the lambda arguments' parameter
 * types, the re-check of every argument against the instantiated parameters, the edge for the
 * expanding-chain pass and the stamp codegen monomorphizes from. Returns the instantiated result. */
/* The guard of the resolved callee, for narrowing at this call. */
static void stamp_guard(tc_check *cc, tc_expr *e, tc_sem *fn, tc_gbind *binds, int nb) {
    tc_sem *claim = tc_sem_guard_type(fn);
    e->guard_index = claim ? tc_sem_guard_param(fn) + 1 : 0;
    e->guard_claim = claim && nb ? tc_subst(cc->sem, claim, binds, nb) : claim;
}

static int given_by_empty_only(tc_expr *e, tc_sem *fn, const tc_gbind *b, int na) {
    int n = 0;
    for (int i = 0; i < na && i < fn->nmembers; i++) {
        tc_sem *p = fn->members[i]->kind == TCS_NULLABLE ? fn->members[i]->elem : fn->members[i];
        if (!sem_mentions_named(fn->members[i], b->name, b->len, 0)) continue;
        if (p->kind == TCS_ARRAY && p->elem) p = p->elem;          /* `xs: T[]` given `[]`: the literal names no element type */
        if (p->kind != TCS_NAMED || !name_eq(p->name, p->namelen, b->name, b->len) || !untyped_empty(e->list[i])) return 0;
        n++;
    }
    return n > 0;
}

/* An argument whose parameter wraps the type parameter (`T[]`, `I<T>`, a function of `T`) gave no
 * evidence: its own mismatch is the error, and that the type argument is not inferred follows from it. */
static int shape_mismatch_for(const tc_expr *e, tc_sem *fn, tc_sem **at, int na, const tc_gbind *b) {
    if (e->rest_k > 0) return 0;                          /* a regrouped rest is an array the call built: it fits */
    for (int i = 0; i < na && i < fn->nmembers; i++) {
        if (!at[i] || at[i]->kind == TCS_ANY || at[i]->kind == TCS_ERROR || at[i]->kind == TCS_NULL) continue;
        if (!sem_mentions_named(fn->members[i], b->name, b->len, 0)) continue;
        tc_sem *p = fn->members[i]->kind == TCS_NULLABLE ? fn->members[i]->elem : fn->members[i];
        if (p->kind != TCS_NAMED) return 1;
    }
    return 0;
}

static tc_sem *bind_generic_fn_call(tc_check *cc, tc_expr *e, tc_decl *chosen_d, tc_sem *chosen, tc_sem **at, int na) {
    tc_gbind binds[16]; int nb = chosen_d->ngenerics > 16 ? 16 : chosen_d->ngenerics;
    for (int i = 0; i < nb; i++) { binds[i].name = chosen_d->generics[i].name; binds[i].len = chosen_d->generics[i].namelen; binds[i].type = NULL; }
    if (e->ntlist > 0 && e->ntlist != nb)
        diag(cc, e, TC_RULE_GENERIC_ARGUMENT_COUNT, "an explicit type argument list gives one type per type parameter: expected %d, got %d", nb, e->ntlist);
    for (int i = 0; i < e->ntlist && i < nb; i++) binds[i].type = tc_lower_type_scoped(cc->sem, cc->scope, e->tlist[i]);
    unsigned gskip = 0;
    generic_infer_binds(cc, e, chosen->members, chosen->nmembers, at, na, binds, nb, e->ntlist, &gskip);
    check_call_opcons(cc, e, chosen_d->opcons, chosen_d->nopcons, binds, nb);
    int context = cc->expect_node == (const void *)e;
    tc_sem *want = context ? (tc_sem *)cc->expect_type : NULL;
    if (want) {                           /* spec 2.5.5: the context supplies what the arguments leave open */
        if (want->kind == TCS_NULLABLE && chosen->elem->kind != TCS_NULLABLE) want = want->elem;
        tc_sem *empty[16];
        for (int g = 0; g < nb; g++) {
            empty[g] = g >= e->ntlist && given_by_empty_only(e, chosen, &binds[g], na) ? binds[g].type : NULL;
            if (empty[g]) binds[g].type = NULL;
        }
        tc_unify(chosen->elem, want, binds, nb); tc_unify_symbolic(chosen->elem, want, binds, nb);
        for (int g = 0; g < nb; g++) if (!binds[g].type) binds[g].type = empty[g];
    }
    if (context || e->rest_k > 0) {                       /* a rest call with no group gives no evidence either way */
        int unknown = 0;
        for (int i = 0; i < na; i++) unknown |= at[i] && (at[i]->kind == TCS_ANY || at[i]->kind == TCS_ERROR);
        for (int g = 0; g < nb && !unknown; g++)
            if (!binds[g].type && !shape_mismatch_for(e, chosen, at, na, &binds[g]))
                diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer type argument '%.*s' of '%.*s': give it explicitly or from the context",
                     binds[g].len, binds[g].name, chosen_d->namelen, chosen_d->name);
    }
    for (int i = 0; i < nb; i++)          /* TCE06002: generic constraints */
        if (chosen_d->generics[i].constraint && binds[i].type &&
            !satisfies_decl_constraint(cc, binds[i].type, chosen_d->generics[i].constraint,
                                       binds, nb, chosen_d, chosen_d->generics, chosen_d->ngenerics))
            diag(cc, e, TC_RULE_GENERIC_BOUND_NOT_SATISFIED, "type argument does not satisfy constraint");
    for (int i = 0; i < na && i < chosen->nmembers; i++) {   /* bidirectional: a lambda arg's inferred params take the (substituted) fn-param types */
        tc_expr *arg = e->list[i];
        if (!arg || arg->kind != TC_E_LAMBDA) continue;
        tc_sem *pf = tc_subst(cc->sem, chosen->members[i], binds, nb);
        if (pf->kind != TCS_FUNCTION) continue;
        for (int j = 0; j < arg->nparams && j < pf->nmembers; j++)
            if (!arg->params[j].type && arg->params[j].name && pf->members[j]->kind != TCS_NAMED)
                record_use_type(cc, arg->params[j].name, arg->params[j].namelen, arg->line, pf->members[j]);
    }
    generic_recheck_args(cc, e, chosen, at, na, binds, nb, gskip);
    record_generic_call(cc, chosen_d, binds, nb, e->line, e->col);
    stamp_call_targs(cc, e, binds, nb);   /* codegen monomorphizes from these */
    tc_gbind rb[16];                      /* the result: a callee parameter left free that shares a name with one of the body's
                                           * reads as free (`any`), never as the body's own parameter */
    for (int i = 0; i < nb; i++) {
        rb[i] = binds[i];
        if (!rb[i].type && cc->scope) {
            tc_sym *g = tc_scope_lookup(cc->scope, rb[i].name, rb[i].len);
            if (g && g->kind == TC_SYM_GENERIC) rb[i].type = P(cc, TCS_ANY);
        }
    }
    stamp_guard(cc, e, chosen, rb, nb);
    return tc_subst(cc->sem, chosen->elem, rb, nb);
}

/* A call of a method with its own type parameters (`fn m<U>(…)`), whatever form reaches it: `recv.m(…)`,
 * a struct prototype method, an operator (`k(…)`, `k[i]`, `k * x`, `-k`) or a bare static `m(…)`. `fn` is
 * the method's signature with the receiver's class arguments substituted, `recv` the receiver (its class
 * arguments feed an operator constraint naming them; NULL for a static), `args` the argument expressions,
 * whichever node holds them. The rules of a free generic function's call: explicit `<…>`, inference,
 * operator constraints and their result parameter (`TCE06004`), bounds (`TCE06002`), the re-check of every
 * argument against the instantiated parameters, and the stamp on `e` codegen monomorphizes from.
 * Returns the instantiated result. */
tc_sem *bind_method_generics(tc_check *cc, tc_expr *e, tc_method *gme, tc_sem *fn, tc_sem *recv, tc_expr **args, tc_sem **at, int na) {
    tc_expr call = *e; call.list = args; call.nlist = na;
    tc_gbind binds[16]; int nb = gme->ngenerics > 16 ? 16 : gme->ngenerics;
    for (int g = 0; g < nb; g++) { binds[g].name = gme->generics[g].name; binds[g].len = gme->generics[g].namelen; binds[g].type = NULL; }
    if (e->ntlist > 0 && e->ntlist != nb)
        diag(cc, e, TC_RULE_GENERIC_ARGUMENT_COUNT, "an explicit type argument list gives one type per type parameter: expected %d, got %d", nb, e->ntlist);
    for (int g = 0; g < e->ntlist && g < nb; g++) binds[g].type = tc_lower_type_scoped(cc->sem, cc->scope, e->tlist[g]);
    unsigned gskip = 0;
    generic_infer_binds(cc, &call, fn->members, fn->nmembers, at, na, binds, nb, e->ntlist, &gskip);
    {   /* `fn m<U || (U + U) -> R>`: a constraint naming the class's `T` reads the receiver's type argument */
        tc_gbind all[32]; int nall = nb;
        for (int g = 0; g < nb; g++) all[g] = binds[g];
        tc_sem *rs = recv && recv->kind == TCS_NULLABLE ? recv->elem : recv;
        tc_decl *rcd = rs && rs->kind == TCS_NOMINAL ? (tc_decl *)rs->decl : NULL;
        for (int g = 0; rcd && g < rcd->ngenerics && nall < 32; g++) {
            all[nall].name = rcd->generics[g].name; all[nall].len = rcd->generics[g].namelen;
            all[nall].type = g < rs->nmembers ? rs->members[g] : NULL; nall++;
        }
        check_call_opcons(cc, e, gme->opcons, gme->nopcons, all, nall);
        for (int g = 0; g < nb; g++) binds[g].type = all[g].type;   /* a result parameter the constraint bound */
    }
    if (e->rest_k > 0)                                    /* a rest call with no group gives no evidence */
        for (int g = 0; g < nb; g++)
            if (!binds[g].type)
                diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer type argument '%.*s' of '%.*s': give it explicitly or from the context",
                     binds[g].len, binds[g].name, gme->namelen, gme->name);
    int constrained = 0;
    for (int g = 0; g < nb; g++) if (gme->generics[g].constraint) constrained = 1;
    if (constrained) {
        tc_decl *owner = gme->lexical_owner;
        tc_decl *binding_owner = owner && owner->kind == TC_D_PROTOTYPE
            ? proto_target_decl(cc, owner) : owner;
        tc_sem *instance = recv && recv->kind == TCS_NULLABLE ? recv->elem : recv;
        int owner_count = binding_owner && !gme->is_static ? binding_owner->ngenerics : 0;
        if (!instance || instance->kind != TCS_NOMINAL || instance->decl != binding_owner)
            instance = NULL;
        if (owner_count < 0 || nb > INT_MAX - owner_count ||
            (size_t)(nb + owner_count) > SIZE_MAX / sizeof(tc_gbind)) abort();
        int count = nb + owner_count;
        tc_gbind *all = count ? malloc((size_t)count * sizeof(*all)) : NULL;
        if (count && !all) abort();
        for (int g = 0; g < nb; g++) all[g] = binds[g];
        for (int g = 0; g < owner_count; g++)
            all[nb + g] = (tc_gbind){binding_owner->generics[g].name,
                binding_owner->generics[g].namelen,
                instance && g < instance->nmembers ? instance->members[g] : NULL};
        int provenance = owner && (!owner_count || (instance && instance->nmembers == owner_count));
        for (int g = 0; g < nb; g++)
            if (gme->generics[g].constraint && binds[g].type &&
                (!provenance || !satisfies_decl_constraint(cc, binds[g].type,
                    gme->generics[g].constraint, all, count, owner, gme->generics, gme->ngenerics)))
                diag(cc, e, TC_RULE_GENERIC_BOUND_NOT_SATISFIED, "type argument does not satisfy constraint");
        free(all);
    }
    generic_recheck_args(cc, &call, fn, at, na, binds, nb, gskip);
    stamp_call_targs(cc, e, binds, nb);
    stamp_guard(cc, e, fn, binds, nb);
    return tc_subst(cc->sem, fn->elem, binds, nb);
}

/* One shape of `f(args)`: an IDENT naming an overload set — THE overload algorithm (arity → exact →
 * assignable → ambiguity), then generic inference, constraint checks and the argument re-check for
 * the winner. Stamps `e->rdecl` so codegen calls that exact declaration. */
/* an identifier callee may name an overload set */
/* A `local` overload of another file is not part of the set that file sees. */
static int overload_hidden(const tc_decl *d) {
    const char *use = tc_scope_cur_src();
    return d->is_local && d->src_path && use && d->src_path != use;
}

static int call_overload_set(tc_check *cc, tc_expr *e, tc_sem **at, int na, tc_sem **rp) {
    if (e->a && cc->scope && (e->a->kind == TC_E_IDENT || (e->a->kind == TC_E_MEMBER && e->a->op != TC_TOK_QDOT && e->a->a))) {
        tc_sym *s = e->a->kind == TC_E_IDENT ? tc_scope_lookup(cc->scope, e->a->name, e->a->namelen) : NULL;
        tc_decl *nsd = e->a->kind == TC_E_MEMBER ? namespace_of_path(cc, e->a->a) : NULL;
        tc_decl *ovl[64]; int nc = 0, any = 0;
        for (int o = 0; s && s->kind == TC_SYM_FN && o < s->noverloads && nc < 64; o++) {
            any = 1;
            if (!overload_hidden(s->overloads[o])) ovl[nc++] = s->overloads[o];
        }
        int declared = 0;
        for (int o = 0; nsd && o < nsd->nsubdecls && nc < 64; o++) {
            tc_decl *sd = nsd->subdecls[o];
            if (!sd || sd->kind != TC_D_FN || !sd->name || !name_eq(sd->name, sd->namelen, e->a->name, e->a->namelen)) continue;
            declared++;
            if (!tc_ns_member_hidden(nsd, sd, NULL)) ovl[nc++] = sd;
        }
        if (nsd && declared < 2) nc = 0;
        if (any || nc > 0) {
            /* THE overload algorithm (spec: arity → exact → assignable → ambiguity), literal-blind;
             * a fallback pick is validated with contextual typing ON, so `proc(42)` against
             * `proc(uint)`/`proc(string)` binds the first and the literal adapts there */
            tc_sem *sigs[64]; int minar[64];
            if (nc == 0) { (*rp) = P(cc, TCS_ERROR); return 1; }

            for (int o = 0; o < nc; o++) { sigs[o] = fn_sig(cc, ovl[o]); minar[o] = required_params(ovl[o]); }
            int first_ok = -1;
            tc_expr **saved_args = cc->ovl_args;
            cc->ovl_args = e->list; cc->ovl_literal_ambiguous = 0;
            int pick = pick_overload(cc, sigs, minar, nc, at, na, 0, &first_ok);
            cc->ovl_args = saved_args;
            if (cc->ovl_literal_ambiguous)
                diag(cc, e, TC_RULE_LITERAL_AMBIGUOUS, "a literal argument of '%.*s' could take more than one numeric type - give it a suffix", e->a->namelen, e->a->name);
            if (pick == TC_OVL_AMBIGUOUS)
                diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' overload accepts these argument types", e->a->namelen, e->a->name);
            if (pick < 0) pick = first_ok;
            if (pick < 0) {                            /* no candidate accepts this many arguments */
                if (!(nc == 1 && direct_cfn_call(cc, e, ovl[0])) && e->rest_k >= 0)
                    diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "no overload accepts %d argument(s)", na);
                (*rp) = sigs[0]->elem;
                return 1;
            }
            tc_sem *chosen = sigs[pick]; tc_decl *chosen_d = ovl[pick];
            if (nsd) e->a->rfn = chosen_d;
            direct_cfn_call(cc, e, chosen_d);
            tc_sem *miss = NULL, *param = NULL;
            if (chosen_d->ngenerics == 0 && nc > 1 && has_scope_param(cc, at, na)) {
                int gen[64];
                for (int o = 0; o < nc; o++) gen[o] = ovl[o]->ngenerics > 0;
                if (!overload_covers_params(cc, sigs, minar, gen, nc, at, na, &miss, &param))
                    report_uncovered(cc, e, e->a->name, e->a->namelen, miss, param);
            } else if (chosen_d->ngenerics == 0)      /* (generic instantiations re-check their args below) */
                for (int i = 0; i < na && i < chosen->nmembers; i++)
                    if (!arg_fits(cc, e->list[i], at[i], chosen, i)) {
                        if (nc == 1)
                            diag(cc, e, arg_code(cc, e->list[i], at[i], chosen, i, NULL, TC_RULE_TYPE_MISMATCH), "argument %d not assignable to the parameter type", i + 1);
                        else
                            diag(cc, e, arg_code(cc, e->list[i], at[i], chosen, i, NULL, cc->concrete_instance ? TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER : TC_RULE_CALL_NO_MATCHING_OVERLOAD), "no overload matches the argument types");
                        break;
                    }
            {
                stamp_guard(cc, e, chosen, NULL, 0);
                e->rdecl = chosen_d;                          /* codegen calls THIS declaration — the file's own overload
                                                               * set, the right file's fn, never a re-lookup by name */
                if (chosen_d->ngenerics > 0) {             /* infer & substitute type params */
                    (*rp) = bind_generic_fn_call(cc, e, chosen_d, chosen, at, na);
                } else {
                    if (e->ntlist > 0)
                        diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: it takes no type arguments", chosen_d->namelen, chosen_d->name);
                    /* The pick may have been made against an argument still typed by an UNBOUND
                     * type parameter, and then WHICH overload applies is settled per instantiation
                     * — pick_overload says so itself (its `open` flag suppresses ambiguity for
                     * exactly this reason) and codegen's reresolve_overload does the deciding.
                     *
                     * Answering with the chosen candidate's CONCRETE return poisons any enclosing
                     * generic call. `clamp(addVal(x, lo), lo, hi)` with `x, lo: T` typed addVal as
                     * `int`, so clamp saw one witness saying `int` and two saying `T`, and
                     * generic_infer_binds applied a sound rule to a false premise. The reference
                     * accepts that program and it runs correctly.
                     *
                     * Where the candidate is shape-preserving at that position — its return IS
                     * that parameter's type — the honest answer is the parameter itself. Where it
                     * is not, the concrete return stands: the result does not vary with the pick. */
                    tc_sem *deferred = NULL;
                    int same_ret = 1;                     /* every candidate returns the same type: the pick does not change it */
                    for (int o = 0; o < nc && same_ret; o++)
                        if (na >= minar[o] && na <= sigs[o]->nmembers && sigs[o]->elem != chosen->elem) same_ret = 0;
                    for (int i = 0; i < na && i < chosen->nmembers && !same_ret; i++)
                        if (at[i] && tc_sem_contains_named(at[i]) &&
                            chosen->members[i] == chosen->elem) { deferred = at[i]; break; }
                    (*rp) = deferred ? deferred : chosen->elem;
                }
                return 1;
            }
        }
    }
    return 0;
}

static void call_apply(tc_check *cc, tc_expr *e, tc_sem *fn, tc_sem **at, int na, tc_sem **rp);
static void call_targs_not_generic(tc_check *cc, tc_expr *e, const tc_method *me);

/* A call on a value whose type is a type parameter of this body (`f: F`, `f: F?`): only a bound that
 * defines `()` proves it callable (spec 2.6.2) — a class or interface named by the bound, or a
 * function-typed bound, which judges the call as that function type. An inline `interface { … }`
 * bound lowers to `any` and proves nothing. Returns 1 when `fn` is such a value, with the call
 * typed in *rp; 0 otherwise. */
static int call_type_param(tc_check *cc, tc_expr *e, tc_sem *fn, tc_sem **at, int na, tc_sem **rp) {
    tc_sem *fb = fn->kind == TCS_NULLABLE ? fn->elem : fn;
    if (fb->kind != TCS_NAMED || !scope_param_in(cc, fb, 0)) return 0;
    tc_sem *bound = generic_constraint(cc, fb);
    if (bound && bound->kind == TCS_FUNCTION && (fn->kind != TCS_NULLABLE || e->op == TC_TOK_QUESTION)) {
        if (bound->flag)
            diag(cc, e, TC_RULE_COROUTINE_DIRECT_CALL, "a coroutine function is not called directly: create a coroutine from it with 'coro' and call that");
        call_apply(cc, e, bound, at, na, rp);
        return 1;
    }
    tc_sem *us = union_bound_operator(cc, e, fb, "()", 2, e->list, at, na, 0);   /* `F: A | B`: every alternative's `()` */
    if (us) {
        if (us->kind == TCS_FUNCTION && fn->kind == TCS_NULLABLE && e->op != TC_TOK_QUESTION)
            diag(cc, e, TC_RULE_CALL_NULLABLE_CALLEE, "a nullable value is not called with '()': test it for null, use '!' or call it with '?()'");
        (*rp) = us->kind == TCS_FUNCTION ? us->elem : us;
        return 1;
    }
    tc_sem *rcv = call_receiver(cc, fb, "()", 2);         /* a join offers every member's overloads */
    tc_sem *m = rcv != fb && (rcv->kind == TCS_NOMINAL || rcv->kind == TCS_JOIN) ? resolve_method_call(cc, e, rcv, "()", 2, e->list, at, na, 1) : NULL;
    if (!m && bound && bound->kind == TCS_ANY)
        diag(cc, e, TC_RULE_CALL_NOT_CALLABLE, "a value of type parameter '%.*s' cannot be called: an inline interface bound is not resolved; declare the interface with 'type' and bound '%.*s' by its name",
             fb->namelen, fb->name, fb->namelen, fb->name);
    else if (!m)
        diag(cc, e, TC_RULE_CALL_NOT_CALLABLE, "a value of type parameter '%.*s' cannot be called: no bound of '%.*s' defines '()'",
             fb->namelen, fb->name, fb->namelen, fb->name);
    else if (fn->kind == TCS_NULLABLE && e->op != TC_TOK_QUESTION)
        diag(cc, e, TC_RULE_CALL_NULLABLE_CALLEE, "a nullable value is not called with '()': test it for null, use '!' or call it with '?()'");
    (*rp) = (m && m->kind == TCS_FUNCTION) ? m->elem : P(cc, TCS_ANY);
    if (m && m->kind == TCS_FUNCTION && e->rmethod && ((tc_method *)e->rmethod)->ngenerics > 0)
        (*rp) = bind_method_generics(cc, e, (tc_method *)e->rmethod, m, rcv, e->list, at, na);
    else if (m && m->kind == TCS_FUNCTION) call_targs_not_generic(cc, e, NULL);
    return 1;
}

/* The callee's nullability against the call's form: `f(args)` needs a value that is not null (TCE09024);
 * `f?(args)` calls when it is not null, and is a warning on a value that never is (TCW09805; a type
 * parameter is never judged). Returns the callee's type with the nullable stripped. */
static tc_sem *call_nullable_callee(tc_check *cc, tc_expr *e, tc_sem *fn) {
    int optional = e->op == TC_TOK_QUESTION;
    if (fn->kind == TCS_NULLABLE && (fn->elem->kind == TCS_FUNCTION || fn->elem->kind == TCS_NOMINAL || fn->elem->kind == TCS_JOIN)) {
        if (!optional)
            diag(cc, e, TC_RULE_CALL_NULLABLE_CALLEE, "a nullable value is not called with '()': test it for null, use '!' or call it with '?()'");
        return fn->elem;
    }
    if (fn->kind == TCS_NULL) {
        if (!optional) diag(cc, e, TC_RULE_CALL_NULLABLE_CALLEE, "a value that is always null here is not called with '()'");
        else           diag(cc, e, TC_RULE_CALL_UNNECESSARY_OPTIONAL, "'?()' on a value that is always null here — the result is always null");
    } else if (optional && fn->kind != TCS_NULLABLE && fn->kind != TCS_NAMED && fn->kind != TCS_ANY && fn->kind != TCS_ERROR)
        diag(cc, e, TC_RULE_CALL_UNNECESSARY_OPTIONAL, "unnecessary '?()' — the value is never null here");
    return fn;
}

/* Spec 2.5.5: type arguments are given only to a generic function. `e` is a call whose callee is not one. */
static void call_targs_not_generic(tc_check *cc, tc_expr *e, const tc_method *me) {
    if (e->ntlist <= 0) return;
    if (me)
        diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: it takes no type arguments", me->namelen, me->name);
    else if (e->a && (e->a->kind == TC_E_IDENT || e->a->kind == TC_E_MEMBER) && e->a->name)
        diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: it takes no type arguments", e->a->namelen, e->a->name);
    else
        diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "this value is not a generic function: it takes no type arguments");
}

/* Apply the typed callee to the typed arguments — the arity / argument-type rules (TCE09023 arity, TCE30001 argument
 * type), generic inference and substitution for a generic callee, coroutine instance resume, a class with a `()`
 * call operator, and the not-callable diagnostic (TCE09022). Produces the call's type in *rp. */
static void call_apply(tc_check *cc, tc_expr *e, tc_sem *fn, tc_sem **at, int na, tc_sem **rp) {
    fn = call_nullable_callee(cc, e, fn);
    if (fn->kind == TCS_FUNCTION) {
        stamp_guard(cc, e, fn, NULL, 0);
        /* a function *value* (a variable, a lambda, a call's or an index's result) carries no
         * default-param info, so the call must supply exactly its parameters → strict arity
         * (TCE09023). Method calls (MEMBER callee) keep their defaults, so they're exempt. */
        if (e->a && e->a->kind != TC_E_MEMBER && na != fn->nmembers) {
            int value = e->a->kind != TC_E_IDENT;
            if (!value && cc->scope) {
                tc_sym *fsym = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
                value = fsym && (fsym->kind == TC_SYM_VAR || fsym->kind == TC_SYM_PARAM);
            }
            if (value)
                diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "function call argument count mismatch: expected %d, got %d", fn->nmembers, na);
        }
        /* Builtin members (arrays/strings) come from prototype files, overload
         * only by arity/param kind, and carry no default params: re-pick the
         * overload for this call and enforce strict arity. */
        if (e->a && e->a->kind == TC_E_MEMBER && e->a->a) {
            tc_sem *bb = type_of(cc, e->a->a);
            if (bb && bb->kind == TCS_NULLABLE) bb = bb->elem;
            const char *pn = NULL; tc_sem *pel = NULL;
            if (bb && bb->kind == TCS_ARRAY)  { pn = "array"; pel = bb->elem; }
            else if (is_string_sem(bb)) pn = "string";
            else if (bb && bb->kind == TCS_NOMINAL) {
                if (bb->decl == &tc_b_coroutine) pn = "coro";
                if (bb->decl == &tc_b_channel)   pn = "channel";
                if (bb->decl == &tc_b_sender)    pn = "sender";
                if (bb->decl == &tc_b_receiver)  pn = "receiver";
                if (bb->decl == &tc_b_inbox)     pn = "inbox";
                if (bb->decl == &tc_b_process)   pn = "process";
                if (pn && bb->decl != &tc_b_coroutine && bb->nmembers > 0) pel = bb->members[0];
            }
            if (pn) {
                tc_method *me = tc_builtin_method_pick(cc, pn, (int)strlen(pn),
                                                       e->a->name, e->a->namelen, at, na);
                if (me) fn = lower_proto_method(cc, me, pel);
                else    diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "function call argument count mismatch: expected %d, got %d", fn->nmembers, na);
                if (me && bb->kind == TCS_ARRAY && na == 1 && name_eq(e->a->name, e->a->namelen, "resize", 6) &&
                    e->list[0]->kind == TC_E_INT) {   /* growth a literal receiver already establishes */
                    tc_expr *rcv = e->a->a;
                    int64_t have = rcv->kind == TC_E_ARRAY ? rcv->nlist :
                        rcv->kind == TC_E_NEW && rcv->nlist == 2 && rcv->list[0]->kind == TC_E_INT ?
                        (int64_t)tc_int_literal(rcv->list[0]->tok.start) : -1;
                    if (have >= 0 && (int64_t)tc_int_literal(e->list[0]->tok.start) > have)
                        diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "'resize' grows this array, so it takes a fill value");
                }
            } else if (!e->rmethod && e->rest_k >= 0) {   /* a prototype method, a namespace or extern function, a function-typed field: no resolver counted it */
                int minar = member_min_params(cc, e->a, fn->nmembers);
                if (na < minar || na > fn->nmembers) {
                    if (minar != fn->nmembers)
                        diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "'%.*s' call argument count mismatch: expected %d to %d, got %d", e->a->namelen, e->a->name, minar, fn->nmembers, na);
                    else
                        diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "'%.*s' call argument count mismatch: expected %d, got %d", e->a->namelen, e->a->name, fn->nmembers, na);
                }
            }
        }
        int m = na < fn->nmembers ? na : fn->nmembers;
        if (cc->self_hidden_call == (const void *)e) m = 0;   /* a hidden Self was reported: the arguments cannot be judged */
        int is_ffi = e->a && e->a->kind == TC_E_MEMBER && extern_of_path(cc, e->a->a);   /* extern-member callee → FFI marshalling rules */
        tc_method *gme = (e->a && e->a->kind == TC_E_MEMBER && e->a->a)
            ? (e->rmethod ? (tc_method *)e->rmethod : (tc_method *)e->a->rmethod) : NULL;
        int ovl_method = 0;
        if (gme && e->a && e->a->kind == TC_E_MEMBER && e->a->a && has_scope_param(cc, at, na))
            ovl_method = method_overloads_cover(cc, e, type_of(cc, e->a->a), e->a->name, e->a->namelen, at, na);
        {   /* `Ns.f(args)` naming a generic function: bound, checked and stamped like an unqualified call */
            tc_decl *nfd = e->a && e->a->kind == TC_E_MEMBER && e->a->a ? namespace_fn_decl(cc, e->a) : NULL;
            if (nfd && nfd->ngenerics > 0) { (*rp) = bind_generic_fn_call(cc, e, nfd, fn, at, na); return; }
        }
        tc_sem *holder = e->a && e->a->kind == TC_E_MEMBER && e->a->a ? (tc_sem *)e->a->a->sem : NULL;
        while (holder && holder->kind == TCS_NULLABLE) holder = holder->elem;
        int kept = holder && holder->kind == TCS_ARRAY;   /* an array's methods keep their arguments in it */
        for (int i = 0; i < m; i++) {
            /* FFI boundary: the reference (oracle) marshals arrays as raw buffers —
             * integer-element arrays bridge across element widths at EXTERN call
             * sites only. The binding sees the array's real element size, so no
             * aliasing hazard exists there: byte movers are bounded by the element
             * count and word writers refuse any other width. Arrays
             * never convert their elements anywhere else. */
            if (is_ffi && at[i] && fn->members[i] && at[i]->kind == TCS_ARRAY &&
                fn->members[i]->kind == TCS_ARRAY &&
                is_int(at[i]->elem->kind) && is_int(fn->members[i]->elem->kind)) {
                if (sem_readonly(at[i]) && tc_sem_param_mut(fn, i) && !sem_readonly(fn->members[i]))
                    diag(cc, e, TC_RULE_MUTABILITY_CONST_ARGUMENT, "argument %d is const, and the parameter is 'mut'", i + 1);
                continue;
            }
            /* An argument that mentions a type parameter of this body, passed to an OVERLOADED method:
             * which overload applies is decided per instantiation (codegen's reresolve_overload), and
             * method_overloads_cover judged the call above against every type the bound admits.
             * `fn via() -> T = this.b.run(this.data)` with `T: f32 | f64` and `run` overloaded on
             * f32[]/f64[] is valid, and neither candidate matches the abstract `T[]`. */
            if (ovl_method && scope_param_in(cc, at[i], 0)) continue;
            int own = gme && gme->ngenerics > 0 && mentions_method_generic(fn->members[i], gme);
            if (!(own && sem_has_channel(fn->members[i])) &&
                !(own ? tc_sem_assignable(cc->sem, generic_witness(cc, fn->members[i], at[i]), arg_receiver(cc, at[i], fn, i))
                      : kept ? arg_fits_kept(cc, e->list[i], at[i], fn, i) : arg_fits(cc, e->list[i], at[i], fn, i)))
                diag(cc, e, arg_code(cc, e->list[i], at[i], fn, i, e->a && e->a->kind == TC_E_MEMBER && e->a->a ? (tc_sem *)e->a->a->sem : NULL, !(e->a && e->a->kind == TC_E_MEMBER &&
                     method_is_overloaded(cc, e, type_of(cc, e->a->a), e->a->name, e->a->namelen)) ? TC_RULE_TYPE_MISMATCH :
                     cc->concrete_instance ? TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER : TC_RULE_CALL_NO_MATCHING_OVERLOAD),
                     "argument %d not assignable to the parameter type", i + 1);
        }
        (*rp) = fn->elem;
        /* METHOD-LEVEL generics (`fn first<T>(xs: T[]) -> T` on a class). `fn` is the
         * method's signature with the RECEIVER's class-level arguments substituted; the
         * method's own T is still TCS_NAMED, so the loop above accepted anything and the
         * result was the raw `T` — `u.first([1u])` typed as `T`, args unchecked, and codegen
         * lowered ONE erased body (string == became a pointer compare). Bind them exactly
         * like a free generic fn: explicit `<T>`, unify, LUB, constraints, re-check, and
         * stamp the node so codegen monomorphizes THIS instantiation. */
        if (e->a && e->a->kind == TC_E_MEMBER && e->a->a && gme && gme->ngenerics > 0) {
            tc_sem *rs = type_of(cc, e->a->a); if (rs && rs->kind == TCS_NULLABLE) rs = rs->elem;
            if (rs && rs->kind == TCS_NAMED) rs = bound_receiver(cc, rs, e->a->name, e->a->namelen);   /* `b: B` with `B: Box<int>`: the bound's instance */
            (*rp) = bind_method_generics(cc, e, gme, fn, rs, e->list, at, na);
        } else
            call_targs_not_generic(cc, e, gme);
    } else if (fn->kind == TCS_NOMINAL && fn->decl == &tc_b_coroutine &&   /* resuming an instance */
               fn->nmembers > 0 && fn->members[0]->kind == TCS_FUNCTION) {
        tc_sem *F = fn->members[0];
        tc_decl *src = coro_instance_src(cc, e->a);   /* defaults are not part of the type: only a known cfn gives them */
        int req = F->nmembers;
        if (src && src->nparams == F->nmembers) { req = 0; for (int i = 0; i < src->nparams; i++) if (!src->params[i].def) req++; }
        e->coro_src = src;
        if (na < req || na > F->nmembers)
            diag(cc, e, TC_RULE_CALL_ARGUMENT_COUNT, "coroutine call argument count mismatch (got %d, expected %d)", na, F->nmembers);
        for (int i = 0; i < na && i < F->nmembers; i++)   /* NOTE: `co([1,2,3])`→uint[] is contradictory in
                                                          * the corpus (valid in one file, TCE30001 in another);
                                                          * keep literal adaptation to protect the FP guard */
            if (!assignable_ctx(cc, e->list[i], at[i], F->members[i]))
                diag(cc, e, TC_RULE_TYPE_MISMATCH, "coroutine call argument %d type mismatch", i + 1);
        (*rp) = F->elem;                              /* yields the wrapped fn's return type */
        call_targs_not_generic(cc, e, NULL);
    } else if (fn->kind == TCS_NOMINAL || fn->kind == TCS_JOIN) {   /* a class, interface or join with a `()` call operator: the resolver picks and stamps the overload */
        int open = operator_overloads_open(cc, e, fn, "()", 2, at, na);
        tc_sem *m = resolve_method_call(cc, e, fn, "()", 2, open ? NULL : e->list, at, na, 1);
        if (!m && sem_is_value_struct(fn) && proto_method(cc, fn, "()", 2)) {   /* an instance of a generic struct: its prototype's `()`, operands judged */
            tc_method *pme = proto_method_decl(cc, fn, "()", 2, na);
            (*rp) = proto_operator_call(cc, e, fn, "()", 2, e->list, at, na);
            if (pme && pme->ngenerics == 0) call_targs_not_generic(cc, e, NULL);
            return;
        }
        if (!m) { m = member_type(cc, NULL, fn, "()", 2); e->rmethod = proto_method_decl(cc, fn, "()", 2, na); }   /* not a class body (struct/builtin): first `()` by name */
        if (!m || m->kind != TCS_FUNCTION) {
            char tn[128];
            if (fn->kind == TCS_NOMINAL && fn->name) snprintf(tn, sizeof tn, "%.*s", fn->namelen, fn->name);
            else tc_sem_to_string(fn, tn, sizeof tn);
            diag(cc, e, TC_RULE_CALL_NOT_CALLABLE, "'%s' defines no '()' operator: its value cannot be called", tn);
        }
        (*rp) = (m && m->kind == TCS_FUNCTION) ? m->elem : P(cc, TCS_ANY);
        if (m && m->kind == TCS_FUNCTION && e->rmethod && ((tc_method *)e->rmethod)->ngenerics > 0)
            (*rp) = bind_method_generics(cc, e, (tc_method *)e->rmethod, m, fn, e->list, at, na);
        else if (m && m->kind == TCS_FUNCTION) call_targs_not_generic(cc, e, NULL);
    } else if (fn->kind == TCS_STRUCT && fn->name && fn->namelen && proto_method(cc, fn, "()", 2)) {
        tc_method *pme = proto_method_decl(cc, fn, "()", 2, na);
        (*rp) = proto_operator_call(cc, e, fn, "()", 2, e->list, at, na);   /* a struct prototype's `()` */
        if (pme && pme->ngenerics == 0) call_targs_not_generic(cc, e, NULL);
    } else if (call_type_param(cc, e, fn, at, na, rp)) {
    } else {
        tc_sem *fb = fn->kind == TCS_NULLABLE ? fn->elem : fn;
        if (is_num(fb->kind) || fb->kind == TCS_BOOL || fb->kind == TCS_STRING ||
            fb->kind == TCS_ARRAY || fb->kind == TCS_TUPLE)
            /* a definitely-non-callable value: `x()` on an int, `a.length()` on the array
             * length PROPERTY, … (nominal/struct/any/named stay quiet: `()` overloads) */
            diag(cc, e, TC_RULE_CALL_NOT_CALLABLE, "this value is not a function and cannot be called");
        (*rp) = P(cc, TCS_ANY);   /* unknown callee (method / builtin) */
    }
}

/* Checks that depend on the finished call type: `e?.m()` propagates the optional chain's nullability. */
static void call_postcheck(tc_check *cc, tc_expr *e, tc_sem **rp) {
    /* `e?.method()` propagates the optional-chain nullability to the result
     * (also when the `?.` sits deeper in the chain: `c?.getData().getValue()`) */
    if (e->a && e->a->kind == TC_E_MEMBER && in_optional_chain(e->a)) {
        if ((*rp)->kind == TCS_TUPLE) {                /* a tuple is never nullable: the chain cannot stand for it, unless the value is dropped */
            if ((const void *)e != cc->dropped_expr)
                diag(cc, e, TC_RULE_TUPLE_MISPLACED_TYPE, "a call producing a tuple cannot end an optional chain: its result cannot be made nullable - test the receiver for null first");
        } else if ((*rp)->kind != TCS_VOID && (*rp)->kind != TCS_ERROR)
            (*rp) = tc_sem_nullable(cc->sem, (*rp));
    }
}

/* `TC_E_CALL` */
/* Is the code being checked part of std.concurrent.shared? Its declarations carry the module's file. */
int in_std_shared(const tc_check *cc) {
    const tc_decl *d = (const tc_decl *)cc->cur_decl;
    if (!d && cc->this_type) d = (const tc_decl *)((tc_sem *)cc->this_type)->decl;
    const char *trusted = cc->module ? cc->module->std_shared_src : NULL;
    return d && d->src_path && trusted && d->src_path == trusted;
}

/* `inbox<T>(cap)`: the VM's ring as a pair, a sender that copies freely
 * and the receive end, `inbox<T>`, that lives in one place. A call of the reserved word with one
 * explicit type argument is this construction, and it is destructured right away:
 * `let (tx, rx) = inbox<T>(cap)`. The node becomes a `TC_E_CHANNEL` with mode 2, typed as the pair
 * and lowered as `channel<T>(cap)` with a ring (`CHAN_NEW` with C = 1). */
static int call_inbox_builtin(tc_check *cc, tc_expr *e, tc_sem **rp) {
    if (!(e->a && e->a->kind == TC_E_IDENT && name_eq(e->a->name, e->a->namelen, "inbox", 5) &&
          e->ntlist == 1 && e->tlist && e->nlist <= 1 &&
          !(cc->scope && tc_scope_lookup(cc->scope, e->a->name, e->a->namelen)))) return 0;
    if (cc->inbox_ctor_ok != (const void *)e)
        diag(cc, e->a, TC_RULE_INBOX_NOT_DESTRUCTURED, "an inbox is destructured where it is made: 'let (tx, rx) = inbox<T>(cap)'");
    tc_expr *cap = e->nlist ? e->list[0] : NULL;
    e->kind = TC_E_CHANNEL; e->mode = 2; e->type = e->tlist[0]; e->a = cap;
    e->list = NULL; e->nlist = 0; e->tlist = NULL; e->ntlist = 0;
    tc_sem *el = tc_lower_type_scoped(cc->sem, cc->scope, e->type);
    check_channel_elem(cc, el, e->type->line, e->type->col);
    check_channel_capacity(cc, cap);
    tc_sem *pair[2] = { builtin_nom(cc, &tc_b_sender, "sender", 6, &el, 1), builtin_nom(cc, &tc_b_inbox, "inbox", 5, &el, 1) };
    (*rp) = tc_sem_tuple(cc->sem, pair, 2);
    return 1;
}

static tc_sem *type_of_call_shapes(tc_check *cc, tc_expr *e);

/* The callee of a call is typed with `cc->in_callee` set, whichever shape types it first; the
 * arguments are typed without it, so a method passed as an argument is a method taken as a value. */
static tc_sem *type_of_call_inner(tc_check *cc, tc_expr *e) {
    int sv = cc->in_callee;
    cc->in_callee = e->a && e->a->kind == TC_E_MEMBER;
    if (cc->in_callee) e->a->is_callee = 1;
    tc_sem *r = type_of_call_shapes(cc, e);
    cc->in_callee = sv;
    return r;
}

/* `t` with the explicit type arguments of call `e` (`f<A, B>(…)`) given to `generics`, when it
 * gives one per parameter; else `t` unchanged. */
static tc_sem *explicit_targs_subst(tc_check *cc, tc_expr *e, const tc_generic *generics, int ngenerics, tc_sem *t) {
    if (ngenerics <= 0 || e->ntlist != ngenerics || ngenerics > 16) return t;
    tc_gbind b[16];
    for (int g = 0; g < ngenerics; g++) {
        b[g].name = generics[g].name; b[g].len = generics[g].namelen;
        b[g].type = tc_lower_type_scoped(cc->sem, cc->scope, e->tlist[g]);
    }
    return tc_subst(cc->sem, t, b, ngenerics);
}

/* Is `x` a value whose type can be taken before the member call on it is resolved: not a
 * type, namespace, module or builtin name, which the member lookup reads by name? */
int receiver_is_value(tc_check *cc, tc_expr *x) {
    while (x && x->kind == TC_E_MEMBER) x = x->a;
    if (!x) return 0;
    if (x->kind != TC_E_IDENT) return 1;
    tc_sym *s = tc_scope_lookup(cc->scope, x->name, x->namelen);
    return s && (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM);
}

/* The signature the arguments of `e` are typed against, before the callee is resolved: the function
 * an identifier names, or the one method `recv.m` or `Class.m` names (not an overload set), with a
 * generic's explicit type arguments substituted, its type parameters in `gens`. NULL when it is not
 * known yet. */
static tc_sem *call_arg_context(tc_check *cc, tc_expr *e, const tc_generic **gens, int *ngens) {
    if (!e->a || !cc->scope) return NULL;
    if (e->a->kind == TC_E_IDENT) {
        tc_sym *cs = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        if (!cs || (cs->kind != TC_SYM_FN && cs->kind != TC_SYM_VAR && cs->kind != TC_SYM_PARAM)) return NULL;
        tc_sem *ct = type_of(cc, e->a);
        if (ct && ct->kind == TCS_NULLABLE && e->op == TC_TOK_QUESTION) ct = ct->elem;   /* `g?(args)`: the parameters of the function it may hold */
        if (!ct || ct->kind != TCS_FUNCTION) return NULL;
        tc_decl *d = cs->kind != TC_SYM_FN ? NULL : cs->noverloads == 1 ? cs->overloads[0] : cs->noverloads == 0 ? cs->decl : NULL;
        if (d && d->kind == TC_D_FN) { ct = explicit_targs_subst(cc, e, d->generics, d->ngenerics, ct); *gens = d->generics; *ngens = d->ngenerics; }
        return ct;
    }
    if (e->a->kind != TC_E_MEMBER || !e->a->a) return NULL;
    tc_decl *td = member_type_receiver(cc, e->a->a);
    if (!receiver_is_value(cc, e->a->a) && !(td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_CLASS)) return NULL;
    int sv = cc->in_callee; cc->in_callee = 0;
    tc_sem *recv = member_receiver_type(cc, e->a->a);
    cc->in_callee = sv;
    if (!recv || recv->kind == TCS_ERROR || recv->kind == TCS_ANY) return NULL;
    recv = call_receiver(cc, recv, e->a->name, e->a->namelen);
    tc_sem *rb = recv && recv->kind == TCS_NULLABLE ? recv->elem : recv;
    const tc_decl *rd = rb && rb->kind == TCS_NOMINAL ? (const tc_decl *)rb->decl : NULL;
    if (!rd || rd->kind != TC_D_TYPE || !rd->aliased ||
        (rd->aliased->kind != TC_T_CLASS && rd->aliased->kind != TC_T_INTERFACE && rd->aliased->kind != TC_T_IMPL)) return NULL;
    if (method_is_overloaded(cc, e, recv, e->a->name, e->a->namelen)) return NULL;
    tc_method *me = NULL;
    tc_sem *ct = member_method(cc, recv, e->a->name, e->a->namelen, &me);
    if (!ct || ct->kind != TCS_FUNCTION) return NULL;
    if (me) { ct = explicit_targs_subst(cc, e, me->generics, me->ngenerics, ct); *gens = me->generics; *ngens = me->ngenerics; }
    return ct;
}

/* The overloads the function name `x` (a plain name or a namespace path) stands for; 0 when it is not an overloaded name. */
static int fn_name_overloads(tc_check *cc, const tc_expr *x, tc_decl **out, int cap) {
    int n = 0;
    if (!x || x->ntlist > 0 || !cc->scope) return 0;
    if (x->kind == TC_E_IDENT) {
        tc_sym *s = tc_scope_lookup(cc->scope, x->name, x->namelen);
        if (!s || s->kind != TC_SYM_FN || s->noverloads < 2) return 0;
        for (int o = 0; o < s->noverloads && n < cap; o++) if (!overload_hidden(s->overloads[o])) out[n++] = s->overloads[o];
    } else if (x->kind == TC_E_MEMBER && x->op != TC_TOK_QDOT && x->a) {
        tc_decl *nsd = namespace_of_path(cc, x->a);
        for (int o = 0; nsd && o < nsd->nsubdecls && n < cap; o++) {
            tc_decl *sd = nsd->subdecls[o];
            if (sd && sd->kind == TC_D_FN && sd->name && name_eq(sd->name, sd->namelen, x->name, x->namelen) && !tc_ns_member_hidden(nsd, sd, NULL)) out[n++] = sd;
        }
    }
    return n < 2 ? 0 : n;
}

/* The signatures an overloaded callee of `e` chooses among (a function name, a namespace path or a method); 0 or 1 when it is not overloaded. */
static int callee_overload_sigs(tc_check *cc, tc_expr *e, tc_sem **sigs, int *minar, int cap) {
    tc_decl *ovl[64];
    int n = fn_name_overloads(cc, e->a, ovl, cap < 64 ? cap : 64);
    if (n > 0) {
        for (int o = 0; o < n; o++) { sigs[o] = fn_sig(cc, ovl[o]); minar[o] = required_params(ovl[o]); if (ovl[o]->ngenerics > 0) return 0; }
        return n;
    }
    if (!e->a || e->a->kind != TC_E_MEMBER || !e->a->a || !receiver_is_value(cc, e->a->a)) return 0;
    int sv = cc->in_callee; cc->in_callee = 0;
    tc_sem *recv = member_receiver_type(cc, e->a->a);
    cc->in_callee = sv;
    if (!recv || recv->kind == TCS_ERROR || recv->kind == TCS_ANY) return 0;
    recv = call_receiver(cc, recv, e->a->name, e->a->namelen);
    return method_overload_sigs(cc, e, recv, e->a->name, e->a->namelen, sigs, minar, cap);
}

/* Does the candidate `sig` accept the arguments typed so far (`at`, NULL where not typed), argument `i` left out? */
static int candidate_takes_others(tc_check *cc, tc_expr **args, tc_sem *sig, tc_sem **at, int na, int i) {
    int fits = 1;
    for (int j = 0; j < na && fits; j++) {
        if (j == i || !at[j]) continue;
        if (is_int_literal(args[j]) || is_float_literal(args[j])) {   /* a literal adapts to a numeric parameter */
            tc_sem *q = sig->members[j];
            if (q && q->kind == TCS_NULLABLE) q = q->elem;
            fits = q && (tc_sem_contains_named(q) || (is_num(q->kind) && (is_int_literal(args[j]) || q->kind == TCS_F32 || q->kind == TCS_F64)));
        } else if (!tc_sem_contains_named(at[j]) && at[j]->kind != TCS_ERROR && at[j]->kind != TCS_ANY && at[j]->kind != TCS_NULL)
            fits = ovl_arg_fits(cc->sem, cc->scope, at[j], sig->members[j]);
    }
    return fits;
}

/* A lambda that takes parameter types from its context (spec 2.9.25) and is not checked yet. */
static int lambda_untyped(const tc_expr *x) {
    if (!x || x->kind != TC_E_LAMBDA || x->sem) return 0;
    for (int i = 0; i < x->nparams; i++) if (!x->params[i].type) return 1;
    return 0;
}

static int lambda_waits_inference(tc_sem *callee_fn, int ngens, const tc_expr *x, int i) {
    if (!callee_fn || ngens <= 0 || i >= callee_fn->nmembers || !lambda_untyped(x)) return 0;
    tc_sem *p = callee_fn->members[i]->kind == TCS_NULLABLE ? callee_fn->members[i]->elem : callee_fn->members[i];
    return p->kind == TCS_FUNCTION && tc_sem_contains_named(p);
}

static void lambdas_after_inference(tc_check *cc, tc_expr *e, tc_sem *callee_fn, const tc_generic *gens, int ngens, tc_sem **at, int na) {
    tc_gbind binds[16]; int nb = ngens > 16 ? 16 : ngens;
    for (int i = 0; i < na; i++) {
        if (at[i]) continue;
        for (int g = 0; g < nb; g++) { binds[g].name = gens[g].name; binds[g].len = gens[g].namelen; binds[g].type = NULL; }
        for (int j = 0; j < na && j < callee_fn->nmembers; j++)
            if (at[j]) tc_unify(callee_fn->members[j], generic_witness(cc, callee_fn->members[j], at[j]), binds, nb);
        tc_sem *want = tc_subst(cc->sem, callee_fn->members[i], binds, nb);
        cc->lam_expected = want->kind == TCS_NULLABLE ? want->elem : want;
        at[i] = type_of(cc, e->list[i]);
        cc->lam_expected = NULL;
    }
}

/* Spec 3.9 step 3: does the lambda `x` satisfy the parameter `want` when it is checked in that context,
 * body included? A trial: nothing of it stays, but the first error it met, in `why`. */
static int lambda_satisfies(tc_check *cc, tc_expr *x, tc_sem *want, char *why, size_t n) {
    tc_trial trial;
    tc_trial_begin(cc, &trial);
    cc->lam_expected = want;
    tc_sem *lt = type_of(cc, x);
    cc->lam_expected = NULL;
    int fits = lt && lt->kind != TCS_ERROR && assignable_ctx(cc, x, lt, want);
    return tc_trial_end(cc, &trial, why, n) == 0 && fits;
}

/* Spec 3.4.2 and 3.9 step 3: a lambda with untyped parameters among `args` is checked in the context of
 * the parameter it is given to. The candidates the other arguments leave give that context; where they
 * give several, each checks the lambda and the one it satisfies is taken, more than one being an
 * ambiguous call. The lambda is then checked there for good and its type put in `at`. A candidate whose
 * parameter is still open (a type parameter of its own) leaves the lambda to the call's own rules. */
static void lambda_args_from_sigs(tc_check *cc, tc_expr *site, const char *nm, int nl, tc_sem **sigs, const int *minar, int nc, tc_expr **args, tc_sem **at, int na) {
    int setter = nl == 3 && memcmp(nm, "[]=", 3) == 0;
    for (int i = 0; i < na; i++) {
        tc_expr *x = args[i];
        if (!lambda_untyped(x)) continue;
        tc_sem *ctx[64]; int nctx = 0, open = 0, counted = 0;
        for (int c = 0; c < nc && !open; c++) {
            if (!sigs[c] || sigs[c]->kind != TCS_FUNCTION || na < minar[c] || na > sigs[c]->nmembers) continue;
            counted++;
            if (!candidate_takes_others(cc, args, sigs[c], at, na, i)) continue;
            tc_sem *p = sigs[c]->members[setter && i == na - 1 ? sigs[c]->nmembers - 1 : i];   /* a store's value is the last parameter */
            if (p && p->kind == TCS_NULLABLE) p = p->elem;
            if (!p) continue;
            if (p->kind == TCS_ANY || tc_sem_contains_named(p)) { open = 1; break; }
            if (p->kind != TCS_FUNCTION || p->nmembers != x->nparams) continue;
            int seen = 0;
            for (int k = 0; k < nctx && !seen; k++) seen = same_type_ctx(cc, ctx[k], p);
            if (!seen && nctx < 64) ctx[nctx++] = p;
        }
        if (open || nctx == 0) continue;
        tc_sem *want = ctx[0];
        if (counted > 1) {                                /* several candidates take this many arguments: each checks the lambda */
            int nfit = 0;
            char note[1024]; size_t used = 0;
            note[0] = 0;
            for (int k = 0; k < nctx; k++) {
                char why[300], ts[160];
                if (lambda_satisfies(cc, x, ctx[k], why, sizeof why)) { if (!nfit) want = ctx[k]; nfit++; continue; }
                tc_sem_to_string(ctx[k], ts, sizeof ts);
                int w = snprintf(note + used, sizeof note - used, "as '%s': %s\n", ts, why[0] ? why : "its result does not fit");
                if (w > 0 && (size_t)w < sizeof note - used) used += (size_t)w;
            }
            if (nfit == 0) {                              /* no candidate takes it: said once, here */
                diag(cc, site, TC_RULE_CALL_NO_MATCHING_OVERLOAD, "no '%.*s' overload accepts this lambda", nl, nm);
                diag_note(cc, site, TC_RULE_CALL_NO_MATCHING_OVERLOAD, note);
                type_of(cc, x);
                at[i] = P(cc, TCS_ERROR);
                x->sem = at[i];
                continue;
            }
            if (nfit > 1)
                diag(cc, site, TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' overload accepts this lambda - write the types of its parameters", nl, nm);
        }
        cc->lam_expected = want;
        at[i] = type_of(cc, x);
        cc->lam_expected = NULL;
    }
}

/* Spec 3.9 step 3: an overloaded function name passed to an overloaded callee is checked in each
 * candidate's parameter context. Among the candidates the other arguments (`at`, NULL where not typed)
 * leave, those whose parameter `i` is the type of exactly one overload of the name give the context;
 * `*several` when they give more than one. NULL when no candidate does. */
static tc_sem *fn_arg_context(tc_check *cc, tc_expr **args, tc_sem **sigs, const int *minar, int nc, tc_sem **at, int na, int i, int *several) {
    tc_decl *names[64]; int nn = fn_name_overloads(cc, args[i], names, 64);
    tc_sem *found = NULL;
    *several = 0;
    for (int c = 0; c < nc && nn > 0; c++) {
        if (!sigs[c] || sigs[c]->kind != TCS_FUNCTION || na < minar[c] || na > sigs[c]->nmembers) continue;
        if (!candidate_takes_others(cc, args, sigs[c], at, na, i)) continue;
        tc_sem *p = sigs[c]->members[i];
        if (p && p->kind == TCS_NULLABLE) p = p->elem;
        if (!p || p->kind != TCS_FUNCTION) continue;
        int hits = 0;
        for (int o = 0; o < nn; o++) {
            tc_sem *sig = fn_sig(cc, names[o]);
            if (!sig || sig->kind != TCS_FUNCTION || sig->nmembers != p->nmembers) continue;
            int same = 1;
            for (int k = 0; k < sig->nmembers && same; k++) same = same_type_ctx(cc, sig->members[k], p->members[k]);
            hits += same;
        }
        if (hits != 1) continue;
        if (!found) found = p;
        else if (!same_type_ctx(cc, found, p)) *several = 1;
    }
    return found;
}

/* An argument whose type needs no context: typed before the others to tell the candidates apart. */
static int arg_types_alone(tc_check *cc, const tc_expr *x) {
    tc_decl *probe[2];
    if (!x) return 0;
    if (x->sem) return 1;
    switch (x->kind) {
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_STR: case TC_E_BOOL: return 1;
        case TC_E_IDENT: return x->ntlist == 0 && fn_name_overloads(cc, x, probe, 2) == 0;
        default: return 0;
    }
}

/* Spec 3.4.2 and 3.9 step 3: an overloaded function name among `args` takes its expected type from the
 * parameter it is passed to: of the one candidate, or of the candidates the other arguments leave. */
static void fn_args_from_sigs(tc_check *cc, tc_expr *site, const char *nm, int nl, tc_sem **sigs, const int *minar, int nc, tc_expr **args, int na) {
    tc_decl *probe[2];
    tc_sem *at[64];
    if (nc <= 0 || na > 64) return;
    for (int i = 0; i < na; i++) at[i] = nc > 1 && arg_types_alone(cc, args[i]) ? type_of(cc, args[i]) : NULL;
    for (int i = 0; i < na; i++) {
        if (!args[i] || args[i]->fn_want || args[i]->sem || fn_name_overloads(cc, args[i], probe, 2) == 0) continue;
        tc_sem *want = NULL;
        if (nc == 1) {
            want = sigs[0] && sigs[0]->kind == TCS_FUNCTION && i < sigs[0]->nmembers ? sigs[0]->members[i] : NULL;
            if (want && want->kind == TCS_NULLABLE) want = want->elem;
            if (want && (want->kind != TCS_FUNCTION || tc_sem_contains_named(want))) want = NULL;
        } else {
            int several = 0;
            want = fn_arg_context(cc, args, sigs, minar, nc, at, na, i, &several);
            if (several) diag(cc, site, TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' overload accepts these argument types", nl, nm);
        }
        if (want) args[i]->fn_want = want;
    }
    if (nc > 1 || !(nm[0] == '_' || (nm[0] >= 'a' && nm[0] <= 'z') || (nm[0] >= 'A' && nm[0] <= 'Z')))   /* one method by name gives its context where it is called */
        lambda_args_from_sigs(cc, site, nm, nl, sigs, minar, nc, args, at, na);
}

void fn_args_context(tc_check *cc, tc_expr *site, tc_sem *recv, const char *nm, int nl, tc_expr **args, int na) {
    tc_decl *probe[2];
    int named = 0;
    for (int i = 0; i < na && !named; i++) named = args[i] && !args[i]->sem && (fn_name_overloads(cc, args[i], probe, 2) > 0 || lambda_untyped(args[i]));
    if (!named || !recv) return;
    recv = call_receiver(cc, recv, nm, nl);               /* a type parameter offers its bound's methods */
    tc_sem *rb = recv->kind == TCS_NULLABLE ? recv->elem : recv;
    tc_sem *sigs[64]; int minar[64], nc = 0;
    if (rb->kind == TCS_STRUCT && rb->name && rb->namelen) {
        sigs[0] = proto_method_arity(cc, rb, nm, nl, na); minar[0] = 0;
        nc = sigs[0] ? 1 : 0;
    } else if (rb->kind == TCS_NOMINAL || rb->kind == TCS_JOIN)
        nc = method_overload_sigs(cc, site, rb, nm, nl, sigs, minar, 64);
    fn_args_from_sigs(cc, site, nm, nl, sigs, minar, nc, args, na);
}

/* The context of a call's overloaded function name arguments where no signature was found before the
 * arguments are typed: a call operator, a variant constructor, a static method, and a callee that is a
 * member of a value or of a namespace (a prototype method, a built-in method, a function held in a field). */
static void call_fn_args_context(tc_check *cc, tc_expr *e, int callee_member, int names) {
    int na = e->nlist;
    if (!e->a || !cc->scope) return;
    if (e->a->kind == TC_E_IDENT) {
        tc_sym *cs = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        if (cs && (cs->kind == TC_SYM_VAR || cs->kind == TC_SYM_PARAM)) fn_args_context(cc, e, type_of(cc, e->a), "()", 2, e->list, na);
        return;
    }
    if (e->a->kind != TC_E_MEMBER || !e->a->a || e->a->op == TC_TOK_QDOT) return;
    tc_decl *td = member_type_receiver(cc, e->a->a);
    if (td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_VARIANT && td->ngenerics == 0) {
        tc_type *vb = td->aliased;
        for (int ci = 0; ci < vb->nctors; ci++) {
            tc_vctor *ct = &vb->ctors[ci];
            if (!name_eq(ct->name, ct->namelen, e->a->name, e->a->namelen) || ct->nparams != na) continue;
            for (int i = 0; i < na; i++)
                if (ct->params[i].type) fn_value_context(cc, e->list[i], lower_decl_type(cc, td, ct->params[i].type));
        }
        return;
    }
    if (td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_CLASS) {
        fn_args_context(cc, e, member_receiver_type(cc, e->a->a), e->a->name, e->a->namelen, e->list, na);
        return;
    }
    if (td || !(receiver_is_value(cc, e->a->a) || namespace_of_path(cc, e->a->a))) return;
    if (receiver_is_value(cc, e->a->a)) {                 /* a value held in a field: its `()` operator takes the arguments */
        tc_sem *recv = member_receiver_type(cc, e->a->a);
        tc_sem *held = recv && recv->kind != TCS_ERROR && recv->kind != TCS_ANY ? member_type(cc, NULL, recv, e->a->name, e->a->namelen) : NULL;
        if (held && held->kind == TCS_NULLABLE) held = held->elem;
        if (held && (held->kind == TCS_NOMINAL || held->kind == TCS_STRUCT)) { fn_args_context(cc, e, held, "()", 2, e->list, na); return; }
    }
    if (!names) return;
    cc->in_callee = callee_member;
    tc_sem *ct = type_of(cc, e->a);
    cc->in_callee = 0;
    if (ct && ct->kind == TCS_NULLABLE) ct = ct->elem;
    if (!ct || ct->kind != TCS_FUNCTION || na > ct->nmembers) return;
    int minar = 0;
    fn_args_from_sigs(cc, e, e->a->name, e->a->namelen, &ct, &minar, 1, e->list, na);
}

static tc_sem *type_of_call_shapes(tc_check *cc, tc_expr *e) {
    if (e->a && e->a->kind == TC_E_MEMBER && e->nlist == 0 &&
        name_eq(e->a->name, e->a->namelen, "copy", 4)) {
        tc_sem *t = type_of(cc, e->a->a);
        if (is_strenum_sem(t)) t = P(cc, TCS_STRING);
        if (t && (t->kind == TCS_STRING || (t->kind == TCS_ARRAY && t->elem->kind == TCS_BYTE))) {
            e->mode = 11;
            if (e->a->a->kind == TC_E_IDENT) e->a->a->mode = 11;
            return tc_sem_unqual(cc->sem, t);            /* its own backing storage (spec 3.1.9): the receiver's const stays behind */
        }
        /* Other receivers retain their normal method resolution. */
    }
    tc_sem *r = P(cc, TCS_ERROR);
    if (call_inbox_builtin(cc, e, &r)) return r;
    {   /* an inbox's receive end: the receiver of this call stays put; an argument is passed on and
         * moves, unless the call sends it over a channel */
        int sends = e->a && e->a->kind == TC_E_MEMBER && e->a->a &&
                    (name_eq(e->a->name, e->a->namelen, "send", 4) || name_eq(e->a->name, e->a->namelen, "trySend", 7)) &&
                    sem_send_end(type_of(cc, e->a->a));
        if (e->a && e->a->kind == TC_E_MEMBER) tc_mark_inbox_use(e->a->a, 1);
        if (!sends) for (int i = 0; i < e->nlist; i++) {
            int again = 0;
            for (int k = 0; k < i; k++)
                again |= e->list[k]->kind == TC_E_IDENT && e->list[i]->kind == TC_E_IDENT &&
                         name_eq(e->list[k]->name, e->list[k]->namelen, e->list[i]->name, e->list[i]->namelen);
            if (!again) tc_mark_inbox_use(e->list[i], 2);
        }
    }
    rest_rewrite_shapes(cc, e);
    tc_sem *local_at[64]; int na = e->nlist;
    tc_sem **at = na <= 64 ? local_at : tc_arena_alloc(cc->scratch, sizeof(*at) * (size_t)na);
    /* contextual typing: when the callee is known before its arguments, each argument is typed
     * against the matching parameter (a lambda's parameters, a literal's elements and fields) */
    int callee_member = cc->in_callee;
    const tc_generic *gens = NULL; int ngens = 0, waiting = 0;
    tc_sem *callee_fn = call_arg_context(cc, e, &gens, &ngens);
    cc->in_callee = 0;
    const void *own_expect_node = cc->expect_node; void *own_expect_type = cc->expect_type;
    tc_sem *osigs[64]; int ominar[64], onc = 0, deferred = 0, names = 0;
    tc_decl *probe[2];
    char local_waits[64], *waits = na <= 64 ? local_waits : tc_arena_alloc(cc->scratch, (size_t)na);
    for (int i = 0; i < na; i++) {                        /* 1: an overloaded function name, 2: a lambda with untyped parameters */
        waits[i] = (char)(e->list[i] && fn_name_overloads(cc, e->list[i], probe, 2) > 0 ? 1 : lambda_untyped(e->list[i]) ? 2 : 0);
        if (waits[i]) deferred = 1;
        if (waits[i] == 1) names = 1;
    }
    if (deferred) onc = callee_overload_sigs(cc, e, osigs, ominar, 64);
    if (deferred && onc < 2 && !callee_fn) call_fn_args_context(cc, e, callee_member, names);
    if (onc < 2) deferred = 0;
    for (int i = 0; i < na; i++) at[i] = NULL;
    for (int pass = 0; pass < (deferred ? 2 : 1); pass++) {
    if (pass) lambda_args_from_sigs(cc, e, e->a->name, e->a->namelen, osigs, ominar, onc, e->list, at, na);
    for (int i = 0; i < na; i++) {
        if (deferred) {                                   /* these wait for the other arguments (spec 3.9 step 3) */
            int named = waits[i] == 1;
            if ((waits[i] != 0) != pass) continue;
            if (named) {
                int several = 0;
                tc_sem *want = fn_arg_context(cc, e->list, osigs, ominar, onc, at, na, i, &several);
                if (several)
                    diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' overload accepts these argument types", e->a->namelen, e->a->name);
                if (want) {
                    cc->expect_node = own_expect_node; cc->expect_type = own_expect_type;
                    e->list[i]->fn_want = want;
                    at[i] = type_of(cc, e->list[i]);
                    continue;
                }
            }
        }
        if (!(deferred && waits[i] == 2) && lambda_waits_inference(callee_fn, ngens, e->list[i], i)) { waiting = 1; continue; }
        if (callee_fn && i < callee_fn->nmembers && e->list[i] && e->list[i]->kind == TC_E_LAMBDA && !(deferred && waits[i] == 2))
            cc->lam_expected = callee_fn->members[i];
        int fixed = !ngens || (ngens <= 16 && e->ntlist == ngens);
        if (callee_fn && i < callee_fn->nmembers && (fixed || !tc_sem_contains_named(callee_fn->members[i]))) {
            if (joins_branches(e->list[i])) cc->join_expected = callee_fn->members[i];
            cc->expect_node = e->list[i]; cc->expect_type = callee_fn->members[i];
            if (callee_fn->members[i]->kind == TCS_FUNCTION) { cc->fnval_node = e->list[i]; cc->fnval_expected = callee_fn->members[i]; }
        }
        at[i] = type_of(cc, e->list[i]);
        if (tuple_not_destructured(cc, e->list[i], at[i])) at[i] = P(cc, TCS_ERROR);
        cc->lam_expected = NULL; cc->join_expected = NULL;
    }
    }
    if (waiting) lambdas_after_inference(cc, e, callee_fn, gens, ngens, at, na);
    cc->in_callee = callee_member;
    cc->expect_node = own_expect_node; cc->expect_type = own_expect_type;
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a && name_eq(e->a->name, e->a->namelen, "init", 4)) {   /* spec 3.1.17: only `new` runs init */
        tc_sem *rs = member_receiver_type(cc, e->a->a);
        if (rs && rs->kind == TCS_NULLABLE) rs = rs->elem;
        tc_decl *rd = rs && rs->kind == TCS_NOMINAL ? (tc_decl *)rs->decl : NULL;
        if (rd && rd->kind == TC_D_TYPE && rd->aliased && (rd->aliased->kind == TC_T_CLASS || rd->aliased->kind == TC_T_IMPL)) {
            diag(cc, e, TC_RULE_CLASS_DIRECT_INIT_CALL, "'init' is called only by 'new': it cannot be called on an existing instance or through the class");
            return P(cc, TCS_ERROR);
        }
    }
    if (call_enclosing_static(cc, e, at, na, &r)) return r;
    if (call_prim_ctor(cc, e, at, na, &r)) return r;
    if (call_process_builtin(cc, e, &r)) return r;
    if (call_variant_ctor(cc, e, at, na, &r)) return r;
    if (call_overload_set(cc, e, at, na, &r)) return r;
    if (e->a && e->a->kind == TC_E_IDENT && cc->scope) {   /* `Box(1)`: a type name is not a function */
        tc_sym *ts = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        const tc_decl *td = ts && ts->kind == TC_SYM_TYPE ? (const tc_decl *)ts->decl : NULL;
        if (td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind != TC_T_VARIANT) {
            if (td->aliased->kind == TC_T_CLASS)
                diag(cc, e, TC_RULE_CALL_NOT_CALLABLE, "'%.*s' is a class, not a function: create an instance with 'new %.*s(...)'",
                     e->a->namelen, e->a->name, e->a->namelen, e->a->name);
            else
                diag(cc, e, TC_RULE_CALL_NOT_CALLABLE, "'%.*s' is a type, not a function: it cannot be called", e->a->namelen, e->a->name);
            return P(cc, TCS_ERROR);
        }
    }
    tc_sem *fn = e->a ? type_of(cc, e->a) : P(cc, TCS_ERROR);
    cc->in_callee = 0;
    if (void_not_a_value(cc, e->a, fn, "it cannot be called")) return P(cc, TCS_ERROR);
    if (fn->kind == TCS_FUNCTION && fn->flag && cc->spawn_call != (const void *)e)   /* a coroutine function held in a value: not called directly */
        diag(cc, e, TC_RULE_COROUTINE_DIRECT_CALL, "a coroutine function is not called directly: create a coroutine from it with 'coro' and call that");
    if (fn->kind == TCS_FUNCTION && e->a && e->a->kind == TC_E_MEMBER && e->a->a && e->a->rmethod) {
        /* `recv.m(args)` / `recv?.m(args)` on a class / interface: pick among m's OVERLOADS by
         * the argument types and stamp the choice for codegen (a bare member access typed the
         * FIRST m); the arguments are validated against `fn` below like any call */
        tc_sem *orig = type_of(cc, e->a->a);
        tc_sem *rcv = call_receiver(cc, orig, e->a->name, e->a->namelen);   /* `x: T` resolves through the bound; `A & B` offers both sides' overloads */
        tc_expr **saved_call_args = cc->ovl_args;
        cc->ovl_args = e->list;
        tc_sem *msig = resolve_method_call(cc, e, rcv, e->a->name, e->a->namelen, NULL, at, na, 0);
        cc->ovl_args = saved_call_args;
        if (msig) {
            fn = msig;
            tc_sem *ob = orig && orig->kind == TCS_NULLABLE ? orig->elem : orig;
            int sd = ob && ob->kind == TCS_NAMED && e->rmethod ? method_ret_self_depth((tc_method *)e->rmethod) : 0;
            if (sd) fn = tc_sem_function_rebuild(cc->sem, msig, msig->members, self_result_as(cc, ob, sd), msig->flag);   /* `-> Self` through a bound: the parameter itself */
        }
    }
    call_apply(cc, e, fn, at, na, &r);
    call_postcheck(cc, e, &r);
    return r;
}

void void_arguments(tc_check *cc, tc_expr *e) {
    const tc_expr *m = e->a && e->a->kind == TC_E_MEMBER ? e->a : NULL;
    const tc_sem *recv = m && m->a ? (const tc_sem *)m->a->sem : NULL;
    if (recv && recv->kind == TCS_ARRAY && recv->elem->kind == TCS_VOID) {
        if (name_eq(m->name, m->namelen, "pop", 3) || name_eq(m->name, m->namelen, "remove", 6) ||
            name_eq(m->name, m->namelen, "indexOf", 7) || name_eq(m->name, m->namelen, "contains", 8))
            diag(cc, e, TC_RULE_EXPR_VOID_VALUE, "'void' has no value - a 'void[]' has no element to read");
        return;
    }
    for (int i = 0; i < e->nlist; i++)
        if (e->list[i]) void_not_a_value(cc, e->list[i], (tc_sem *)e->list[i]->sem, "it cannot be an argument");
}

tc_sem *type_of_call(tc_check *cc, tc_expr *e) {
    void *sv_callee = cc->callee_ident;
    e->guard_index = 0;
    cc->callee_ident = e->a && e->a->kind == TC_E_IDENT ? e->a : NULL;
    int before = cc->errors;
    tc_sem *r = type_of_call_inner(cc, e);
    cc->callee_ident = sv_callee;
    if (cc->errors == before) void_arguments(cc, e);
    r = const_actual_result(cc, e, r);
    if (!e->rdecl && e->a && e->a->kind == TC_E_IDENT && cc->scope) {   /* a call to a nested `fn`: codegen finds its entry by the declaration */
        tc_sym *s = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        if (s && s->kind == TC_SYM_FN && s->decl && s->decl->kind == TC_D_FN && s->decl->is_nested) e->rdecl = s->decl;
    }
    if (e->op == TC_TOK_QUESTION) {                                       /* `f?(args)`: null when f is */
        tc_sym *s = e->a && e->a->kind == TC_E_IDENT && cc->scope ? tc_scope_lookup(cc->scope, e->a->name, e->a->namelen) : NULL;
        if (s && s->kind == TC_SYM_FN)
            diag(cc, e, TC_RULE_CALL_UNNECESSARY_OPTIONAL, "unnecessary '?()' — the value is never null here");
        if (r->kind == TCS_TUPLE) {
            if ((const void *)e != cc->dropped_expr)
                diag(cc, e, TC_RULE_TUPLE_MISPLACED_TYPE, "a call producing a tuple cannot be optional: its result cannot be made nullable - test the value for null first");
        }
        else if (r->kind != TCS_VOID && r->kind != TCS_NEVER && r->kind != TCS_ANY && r->kind != TCS_ERROR)
            r = tc_sem_nullable(cc->sem, r);
    }
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->mode != 1 && e->nlist == 1) {
        tc_sem *h = e->a->a ? (tc_sem*)e->a->a->sem : NULL;
        if (h && h->kind == TCS_NOMINAL && (h->decl == &tc_b_channel || h->decl == &tc_b_sender) &&
            (name_eq(e->a->name,e->a->namelen,"send",4) || name_eq(e->a->name,e->a->namelen,"trySend",7)) && h->nmembers && tc_lightweight(cc, h->members[0]) == 0)
            diag(cc, e, TC_RULE_CHANNEL_NOT_LIGHTWEIGHT, "a channel message must be a lightweight value: a number, bool, enum or string, or a flat struct or variant of those; build anything else with 'with ch.send { ... }'");
    }
    return r;
}
