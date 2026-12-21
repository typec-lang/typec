/**
 * tc_chk_infer.c - GENERIC INFERENCE, kept apart from the relation that consumes it (typescript-go splits the same
 * seam: inference.go vs relater.go): binding a declaration's type parameters, inferring them from
 * the argument types at a call, re-checking the arguments against the SUBSTITUTED parameters, the
 * strict-return rule, and whether an inferred argument satisfies its constraint.
 */
#include "tc_chk.h"

void bind_generics(tc_check *cc, tc_scope *s, const tc_generic *gs, int n) {
    tc_sem *ct[64]; int m = n > 64 ? 64 : n;
    if (cc->ninstance_binds) {
        const tc_gbind *ib = cc->instance_binds;
        int bound = 0;
        for (int i = 0; i < m; i++)
            for (int k = 0; k < cc->ninstance_binds; k++)
                if (name_eq(gs[i].name, gs[i].namelen, ib[k].name, ib[k].len)) {
                    tc_sym *y = tc_scope_add(s, TC_SYM_TYPE, gs[i].name, gs[i].namelen, NULL);
                    y->type = ib[k].type; bound++;
                    break;
                }
        if (bound == m) return;
    }
    int base = s->nsyms;
    for (int i = 0; i < m; i++)
        tc_scope_add(s, TC_SYM_GENERIC, gs[i].name, gs[i].namelen, NULL);
    for (int i = 0; i < m; i++) {
        ct[i] = gs[i].constraint ? tc_lower_type_scoped(cc->sem, s, gs[i].constraint) : NULL;
        s->syms[base + i].decl_type = ct[i];
    }
    for (int i = 0; i < m; i++) {
        /* Member lookup uses the terminal bound; scoped proof retains each declared edge.
         * Invalid cycles remain unbounded here and are diagnosed by check_generic_constraints. */
        int k = i, steps = 0;
        while (ct[k] && ct[k]->kind == TCS_NAMED && steps++ <= m) {
            int j = -1;
            for (int q = 0; q < m; q++) if (name_eq(ct[k]->name, ct[k]->namelen, gs[q].name, gs[q].namelen)) { j = q; break; }
            if (j < 0) break;
            k = j;
        }
        s->syms[base + i].type = (ct[k] && ct[k]->kind != TCS_NAMED) ? ct[k] : NULL;
    }
}

/* TCE06002: a generic parameter's constraint chain must reach a TYPE — `<T: T>` / `<T: U, U: T>`
 * constrain nothing (and used to overflow the checker's stack through the member hook). `<U: I, V: U>`
 * is fine: V shares U's constraint. One rule for fns, methods and generic types. */
void check_generic_constraints(tc_check *cc, const tc_generic *gs, int n, uint32_t line, uint32_t col) {
    for (int i = 0; i < n; i++)
        for (int j = 0; j < i; j++)
            if (name_eq(gs[j].name, gs[j].namelen, gs[i].name, gs[i].namelen)) {
                diag_at(cc, line, col, TC_RULE_GENERIC_DUPLICATE_PARAMETER, "duplicate type parameter '%.*s'", gs[i].namelen, gs[i].name);
                break;
            }
    for (int i = 0; i < n; i++) check_type_reach(cc, gs[i].constraint);
    for (int i = 0; i < n; i++) {
        int k = i, steps = 0;
        for (;;) {                                        /* follow same-list constraint names; a return to i is a cycle */
            tc_type *c = gs[k].constraint;
            if (!c || c->kind != TC_T_NAME) break;
            int j = -1;
            for (int q = 0; q < n; q++) if (name_eq(c->name, c->namelen, gs[q].name, gs[q].namelen)) { j = q; break; }
            if (j < 0) break;
            if (j == i || steps++ > n) {
                diag_at(cc, gs[i].constraint->line, gs[i].constraint->col, TC_RULE_GENERIC_BOUND_CYCLE,
                        "constraint of generic parameter '%.*s' is cyclic (it never names a type)", gs[i].namelen, gs[i].name);
                break;
            }
            k = j;
        }
    }
}

/* TCE06010, spec 2.6.1. `outer` is the scope around the declaration, `own` its type's name or NULL. */
void check_generic_shadow(tc_check *cc, tc_scope *outer, const tc_generic *gs, int n, const char *own, int ownlen,
                          uint32_t line, uint32_t col) {
    for (int i = 0; i < n; i++) {
        const char *nm = gs[i].name; int nl = gs[i].namelen;
        tc_sym *y = outer ? tc_scope_lookup(outer, nm, nl) : NULL;
        const char *what = NULL;
        if (own && name_eq(nm, nl, own, ownlen)) what = "the name of the type it belongs to";
        else if (y && y->kind == TC_SYM_GENERIC) what = "an enclosing type parameter";
        else if (y && y->kind == TC_SYM_TYPE && name_visible(cc, y)) what = "a type visible here";
        else if (tc_is_builtin_type(nm, nl)) what = "a built-in type";
        if (what)
            diag_at(cc, line, col, TC_RULE_GENERIC_SHADOWED_TYPE_NAME, "type parameter '%.*s' hides %s: choose a distinct name", nl, nm, what);
    }
}

/* the constraint a generic parameter named `g` carries in the current scope, or NULL */
tc_sem *generic_constraint(tc_check *cc, const tc_sem *g) {
    if (!cc->scope || !g || g->kind != TCS_NAMED) return NULL;
    tc_sym *y = tc_scope_lookup(cc->scope, g->name, g->namelen);
    return (y && y->kind == TC_SYM_GENERIC) ? (tc_sem *)y->type : NULL;
}

static int bound_fit(tc_check *cc, tc_sem *arg, tc_sem *bound) {
    if (arg->contains_function || bound->contains_function ||
        (arg->kind == TCS_NOMINAL && bound->kind == TCS_NOMINAL && arg->decl == bound->decl &&
         (arg->nmembers || bound->nmembers)))
        return prove_type_ctx(cc, arg, bound, TC_REL_CONVERSION_FREE);
    return tc_sem_assignable(cc->sem, arg, bound);
}

static int sat_sem(tc_check *cc, tc_sem *arg, tc_sem *cs);

/* Does the type argument `arg` satisfy a lowered bound `cs` (spec 2.6.2)? A struct bound takes an
 * assignable struct; a union bound some member; a join bound every member; a class, enum or
 * variant bound an assignable type; an interface bound a nominal that implements it, and never a
 * value without methods unless the interface declares none. An enclosing type parameter is
 * decided by its own bound (an unbounded one satisfies nothing with members); a join value fits a
 * bound any of its members fits; `any`, error and `never` pass. */
static int sat_sem(tc_check *cc, tc_sem *arg, tc_sem *cs) {
    if (!cs || !arg) return 1;
    if (arg == cs) return 1;
    if (arg->kind == TCS_ANY || arg->kind == TCS_ERROR || arg->kind == TCS_NEVER) { TC_LENIENT("any / error / never argument against a bound"); return 1; }
    if (arg->kind == TCS_NAMED) {                        /* an enclosing parameter: decided by ITS bound */
        tc_sem *ac = generic_constraint(cc, arg);
        if (!ac || ac == arg) return cs->kind == TCS_NOMINAL && is_iface_nominal(cs) && ((tc_decl *)cs->decl)->aliased->nmethods == 0;
        return sat_sem(cc, ac, cs);
    }
    if (arg->kind == TCS_UNION && cs->kind != TCS_NOMINAL) {   /* a union value may be any member: all must fit */
        for (int i = 0; i < arg->nmembers; i++) if (!sat_sem(cc, arg->members[i], cs)) return 0;
        return 1;
    }
    switch (cs->kind) {
        case TCS_STRUCT:                                 /* `T: A` with A a struct, or a join of structs (lowered merged) */
            return bound_fit(cc, arg, cs);
        case TCS_UNION:                                  /* `T: Num` with Num an alias of `int | f64`: some member */
            for (int i = 0; i < cs->nmembers; i++)
                if (bound_fit(cc, arg, cs->members[i]) || sat_sem(cc, arg, cs->members[i])) return 1;
            return 0;
        case TCS_JOIN:                                   /* `T: PM` with PM an alias of `Printable & Movable`: every member */
            for (int i = 0; i < cs->nmembers; i++) if (!sat_sem(cc, arg, cs->members[i])) return 0;
            return 1;
        case TCS_NOMINAL: break;
        case TCS_ANY: case TCS_ERROR: case TCS_NAMED: TC_LENIENT("unresolved bound"); return 1;
        default: return bound_fit(cc, arg, cs);   /* a primitive, array, nullable or function member of a union alias */
    }
    tc_decl *cd = (tc_decl *)cs->decl;
    if (!cd || cd->kind != TC_D_TYPE || !cd->aliased || cd->aliased->kind != TC_T_INTERFACE)
        return bound_fit(cc, arg, cs);   /* a class/enum/variant constraint: plain assignability */
    if (arg->kind == TCS_NOMINAL) {
        /* Instantiated, like the assignment path: `fn f<X: I<string>>(x: X)` handed an `Impl<int>`
         * must FAIL. Comparing declarations alone let the constraint through and the body then
         * called `.length()` on an int — a segfault, and a SEPARATE entry point from
         * assignable_to_nominal, so it needed its own fix. */
        return prove_type_ctx(cc, arg, cs, TC_REL_CONVERSION_FREE);
    }
    if (arg->kind == TCS_JOIN) {                         /* an interface join value fits each of its components */
        for (int i = 0; i < arg->nmembers; i++) if (sat_sem(cc, arg->members[i], cs)) return 1;
        return prove_type_ctx(cc, arg, cs, TC_REL_CONVERSION_FREE);   /* or the join as one interface holds every requirement */
    }
    if (arg->kind == TCS_UNION) {                        /* a union value may be any member: all must fit */
        for (int i = 0; i < arg->nmembers; i++) if (!sat_sem(cc, arg->members[i], cs)) return 0;
        return 1;
    }
    return cd->aliased->nmethods == 0;                   /* a primitive, struct, array, tuple, function or nullable has no methods */
}

/* Does the type argument `arg` satisfy a generic param's `constraint`, written as syntax? The
 * inline forms (`A | B`, `A & B`, `interface { … }`) are taken apart here, since an anonymous
 * interface has no lowered type; everything else lowers and goes to sat_sem. `binds` (may be
 * NULL) are the call's type arguments: a bound that names the parameters (`K: Equatable<K>`) is
 * checked with them substituted, or `K` stays an unresolved name. */
static tc_sem *constraint_type(tc_check *cc, tc_scope *home, const char *source, tc_type *type) {
    const char *previous = tc_scope_cur_src();
    tc_scope_prefer_src(source, cc->module);
    tc_sem *result = tc_lower_type_scoped(cc->sem, home, type);
    leave_decl_src(cc, previous);
    return result;
}

static int constraint_in(tc_check *cc, tc_sem *arg, tc_type *constraint,
                         tc_gbind *binds, int nb, tc_scope *home, const char *source);

/* A join is one interface holding the methods of all its members (spec 3.1.26): it meets an inline
 * interface when each requirement is met by some member. */
static int join_proves_iface(tc_check *cc, tc_sem *join, tc_type *constraint,
                             tc_gbind *binds, int nb, tc_scope *home, const char *source) {
    for (int s = 0; s < constraint->nsupers; s++)
        if (!constraint_in(cc, join, constraint->supers[s], binds, nb, home, source)) return 0;
    for (int m = 0; m < constraint->nmethods; m++) {
        tc_type *one = tc_arena_alloc(cc->scratch, sizeof *one);
        *one = *constraint;
        one->methods = &constraint->methods[m]; one->nmethods = 1; one->supers = NULL; one->nsupers = 0;
        int met = 0;
        for (int i = 0; i < join->nmembers && !met; i++)
            met = join->members[i]->kind == TCS_NOMINAL &&
                  prove_iface_body_ctx(cc, join->members[i], one, binds, nb, home, source);
        if (!met) return 0;
    }
    return 1;
}

static int constraint_in(tc_check *cc, tc_sem *arg, tc_type *constraint,
                         tc_gbind *binds, int nb, tc_scope *home, const char *source) {
    if (constraint->kind == TC_T_UNION) {                /* `T: int | f64`, `T: A | B` — the arg must fit SOME member */
        if (arg->kind == TCS_ANY || arg->kind == TCS_ERROR || arg->kind == TCS_NEVER)
            { TC_LENIENT("unresolved type argument; monomorphisation re-checks"); return 1; }
        if (arg->kind == TCS_NAMED) {                    /* an enclosing parameter: decided by ITS bound */
            tc_sem *ac = generic_constraint(cc, arg);
            if (!ac || ac == arg) return 0;
            arg = ac;
        }
        if (arg->kind == TCS_UNION) {                    /* a union (an enclosing `U: int | f64`): every member must fit some member */
            for (int i = 0; i < arg->nmembers; i++)
                if (!constraint_in(cc, arg->members[i], constraint, binds, nb, home, source)) return 0;
            return 1;
        }
        for (int i = 0; i < constraint->nlist; i++) {    /* each member by ITS rule: a class fits an interface member by
                                                          * implementing it, which plain assignability does not see
                                                          * (layered gfnx_generic_multi_constraint) */
            tc_sem *ms = constraint_type(cc, home, source, constraint->list[i]);
            if (binds) ms = tc_subst(cc->sem, ms, binds, nb);
            if (ms == arg || bound_fit(cc, arg, ms)) return 1;
            int by_rule = constraint->list[i]->kind == TC_T_INTERFACE || constraint->list[i]->kind == TC_T_JOIN ||
                          constraint->list[i]->kind == TC_T_UNION || is_iface_nominal(ms);
            if (by_rule && constraint_in(cc, arg, constraint->list[i], binds, nb, home, source)) return 1;   /* primitives stay strict */
        }
        return 0;
    }
    if (constraint->kind == TC_T_JOIN) {                 /* `T: A & B` — every member */
        tc_sem *joined = constraint_type(cc, home, source, constraint);
        if (binds) joined = tc_subst(cc->sem, joined, binds, nb);
        if (joined->kind == TCS_STRUCT) return sat_sem(cc, arg, joined);
        for (int i = 0; i < constraint->nlist; i++)
            if (!constraint_in(cc, arg, constraint->list[i], binds, nb, home, source)) return 0;
        return 1;
    }
    if (constraint->kind == TC_T_INTERFACE) {            /* inline anonymous constraint */
        if (arg->kind == TCS_NOMINAL)
            return prove_iface_body_ctx(cc, arg, constraint, binds, nb, home, source);
        if (arg->kind == TCS_ANY || arg->kind == TCS_ERROR || arg->kind == TCS_NEVER)
            { TC_LENIENT("anonymous-interface constraint vs any/never arg"); return 1; }
        if (arg->kind == TCS_NAMED) {                    /* an enclosing parameter: decided by ITS bound */
            tc_sem *ac = generic_constraint(cc, arg);
            if (!ac || ac == arg) return constraint->nmethods == 0;
            if (ac->kind == TCS_NOMINAL) return prove_iface_body_ctx(cc, ac, constraint, binds, nb, home, source);
            if (ac->kind == TCS_JOIN) return join_proves_iface(cc, ac, constraint, binds, nb, home, source);
            return constraint->nmethods == 0;
        }
        if (arg->kind == TCS_JOIN) return join_proves_iface(cc, arg, constraint, binds, nb, home, source);
        return constraint->nmethods == 0;                /* a primitive, struct, array, tuple or function has no methods → fails a non-empty iface */
    }
    tc_sem *cs = constraint_type(cc, home, source, constraint);
    if (binds) cs = tc_subst(cc->sem, cs, binds, nb);
    return sat_sem(cc, arg, cs);
}

int satisfies_constraint_b(tc_check *cc, tc_sem *arg, tc_type *constraint, tc_gbind *binds, int nb) {
    return constraint_in(cc, arg, constraint, binds, nb, cc->scope, tc_scope_cur_src());
}

int satisfies_decl_constraint(tc_check *cc, tc_sem *arg, tc_type *constraint,
                              tc_gbind *binds, int nb, tc_decl *owner,
                              tc_generic *generics, int ngenerics) {
    if (!owner) return 0;
    tc_arena arena;
    tc_arena_init(&arena, 4096);
    tc_scope *global = cc->global_scope ? cc->global_scope : cc->scope;
    tc_scope *home = tc_scope_decl_home(&arena, global, cc->scope, owner);
    home = tc_scope_new(&arena, home);
    tc_decl *binding_owner = owner->kind == TC_D_PROTOTYPE ? proto_target_decl(cc, owner) : owner;
    for (int i = 0; binding_owner && i < binding_owner->ngenerics; i++)
        tc_scope_add(home, TC_SYM_GENERIC, binding_owner->generics[i].name,
                     binding_owner->generics[i].namelen, NULL);
    for (int i = 0; i < ngenerics; i++)
        tc_scope_add(home, TC_SYM_GENERIC, generics[i].name, generics[i].namelen, NULL);
    int result = constraint_in(cc, arg, constraint, binds, nb, home, owner->src_path);
    tc_arena_destroy(&arena);
    return result;
}

/* A generic type's arguments against the bounds its declaration puts on them (`Box<K: Hashable>`
 * written or inferred as `Box<string>`). The bounds resolve in the declaration's home scope, with
 * the arguments substituted, so a user who imports only `Box` is checked all the same. */
int type_args_satisfy_bounds(tc_check *cc, tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t || t->kind != TCS_NOMINAL || !t->decl || sem_is_builtin_decl(t->decl) || t->nmembers == 0) return 1;
    tc_decl *d = (tc_decl *)t->decl;
    if (d->kind != TC_D_TYPE || d->ngenerics == 0) return 1;
    int n = d->ngenerics < t->nmembers ? d->ngenerics : t->nmembers;
    if (n > 16) n = 16;
    tc_gbind b[16];
    for (int i = 0; i < n; i++) { b[i].name = d->generics[i].name; b[i].len = d->generics[i].namelen; b[i].type = t->members[i]; }
    int ok = 1;
    for (int i = 0; i < n && ok; i++)
        if (d->generics[i].constraint &&
            !satisfies_decl_constraint(cc, t->members[i], d->generics[i].constraint,
                                       b, n, d, d->generics, d->ngenerics)) ok = 0;
    return ok;
}

/* Spec 2.3.4: a generic type's operator constraints (`<T || (T + T) -> T>`) hold wherever it is
 * written with concrete arguments; a symbolic argument is judged where it is instantiated. */
void check_type_opcons(tc_check *cc, tc_sem *t, uint32_t line, uint32_t col) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t || t->kind != TCS_NOMINAL || !t->decl || sem_is_builtin_decl(t->decl) || t->nmembers == 0) return;
    tc_decl *d = (tc_decl *)t->decl;
    if (d->kind != TC_D_TYPE || d->ngenerics == 0 || d->nopcons == 0 || d->ngenerics != t->nmembers || d->ngenerics > 16) return;
    tc_gbind b[16];
    for (int i = 0; i < d->ngenerics; i++) {
        tc_sem *a = t->members[i];
        if (!a || a->kind == TCS_NAMED || a->kind == TCS_ANY || a->kind == TCS_ERROR || tc_sem_contains_named(a)) return;
        b[i].name = d->generics[i].name; b[i].len = d->generics[i].namelen; b[i].type = a;
    }
    for (int oc = 0; oc < d->nopcons; oc++) {
        tc_opcon *o = &d->opcons[oc];
        if (!o->expr) continue;
        if (!opcon_satisfied(cc, o->expr, b, d->ngenerics)) {
            diag_at(cc, line, col, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint of '%.*s' not satisfied by the type argument", d->namelen, d->name);
            continue;
        }
        if (opcon_mixed_numeric(cc, o->expr, b, d->ngenerics)) {
            diag_at(cc, line, col, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint of '%.*s' not satisfied: two different numeric types never mix", d->namelen, d->name);
            continue;
        }
        if (!o->result) continue;
        tc_sem *rt = eval_opcon(cc, o->expr, b, d->ngenerics);
        tc_sem_kind rk;
        tc_sem *want = NULL;
        if (prim_ctor_kind(o->result, o->resultlen, &rk)) want = P(cc, rk);
        else for (int i = 0; i < d->ngenerics; i++)
            if (b[i].len == o->resultlen && memcmp(b[i].name, o->result, (size_t)o->resultlen) == 0) want = b[i].type;
        if (want && rt->kind != TCS_ANY && rt != want && !tc_sem_assignable(cc->sem, rt, want))
            diag_at(cc, line, col, TC_RULE_GENERIC_OPERATOR_NOT_SATISFIED, "operator constraint of '%.*s' not satisfied: the operator does not give the declared result", d->namelen, d->name);
    }
}

/* A generic type's arguments against the operator constraints its declaration puts on them
 * (`Acc<T || (T + T) -> T>` as `Acc<W>`): every operator exists on the argument and gives the
 * declared result. An argument that is an enclosing type parameter answers from its own bound. */
int type_args_satisfy_opcons(tc_check *cc, tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t || t->kind != TCS_NOMINAL || !t->decl || sem_is_builtin_decl(t->decl) || t->nmembers == 0) return 1;
    tc_decl *d = (tc_decl *)t->decl;
    if (d->kind != TC_D_TYPE || d->ngenerics == 0 || d->nopcons == 0) return 1;
    int n = d->ngenerics < t->nmembers ? d->ngenerics : t->nmembers;
    if (n > 16) n = 16;
    tc_gbind b[16];
    for (int i = 0; i < n; i++) { b[i].name = d->generics[i].name; b[i].len = d->generics[i].namelen; b[i].type = t->members[i]; }
    for (int oc = 0; oc < d->nopcons; oc++) {
        tc_opcon *o = &d->opcons[oc];
        if (!o->expr) continue;
        if (!opcon_satisfied(cc, o->expr, b, n) || opcon_mixed_numeric(cc, o->expr, b, n)) return 0;
        if (!o->result) continue;
        tc_sem *rt = eval_opcon(cc, o->expr, b, n);
        tc_sem_kind rk;
        if (prim_ctor_kind(o->result, o->resultlen, &rk)) { if (rt->kind != TCS_ANY && rt->kind != rk) return 0; continue; }
        for (int i = 0; i < n; i++)
            if (b[i].len == o->resultlen && memcmp(b[i].name, o->result, (size_t)o->resultlen) == 0 && b[i].type &&
                rt->kind != TCS_ANY && b[i].type->kind != TCS_ANY && !assignable_ctx(cc, NULL, rt, b[i].type)) return 0;
    }
    return 1;
}

static int inference_channel_type(tc_sem *t) {
    return t && t->kind == TCS_NOMINAL &&
        (t->decl == &tc_b_channel || t->decl == &tc_b_sender || t->decl == &tc_b_receiver || t->decl == &tc_b_inbox);
}

int sem_has_channel(tc_sem *t) {
    if (!t) return 0;
    tc_sem *local[32], **seen = local;
    size_t count = 1, capacity = 32;
    seen[0] = t;
    int found = 0;
    for (size_t next = 0; next < count && !found; next++) {
        tc_sem *node = seen[next];
        if (inference_channel_type(node)) { found = 1; break; }
        for (int i = -1; i < node->nmembers; i++) {
            tc_sem *child = i < 0 ? node->elem : node->members[i];
            if (!child) continue;
            size_t j = 0;
            while (j < count && seen[j] != child) j++;
            if (j < count) continue;
            if (count == capacity) {
                if (capacity > SIZE_MAX / (2 * sizeof(*seen))) goto out_of_memory;
                size_t grown_capacity = capacity * 2;
                tc_sem **grown = malloc(grown_capacity * sizeof(*grown));
                if (!grown) goto out_of_memory;
                memcpy(grown, seen, count * sizeof(*grown));
                if (seen != local) free(seen);
                seen = grown; capacity = grown_capacity;
            }
            seen[count++] = child;
        }
    }
    if (seen != local) free(seen);
    return found;
out_of_memory:
    fprintf(stderr, "typec: out of memory (channel inference validation)\n");
    abort();
}

typedef struct channel_witness_state {
    tc_sem *param, *arg;
    int invariant;
} channel_witness_state;

typedef struct channel_witness_walk {
    channel_witness_state *seen;
    size_t count, capacity;
    int heap, found;
} channel_witness_walk;

static void infer_channel_witness_visit(tc_sem *param, tc_sem *arg, tc_gbind *pin,
                                       int invariant, channel_witness_walk *walk) {
    if (!param) return;
    for (size_t i = 0; i < walk->count; i++)
        if (walk->seen[i].param == param && walk->seen[i].arg == arg &&
            walk->seen[i].invariant == invariant) return;
    if (walk->count == walk->capacity) {
        if (walk->capacity > SIZE_MAX / (2 * sizeof(*walk->seen))) goto out_of_memory;
        size_t grown_capacity = walk->capacity * 2;
        channel_witness_state *grown = malloc(grown_capacity * sizeof(*grown));
        if (!grown) goto out_of_memory;
        memcpy(grown, walk->seen, walk->count * sizeof(*grown));
        if (walk->heap) free(walk->seen);
        walk->seen = grown; walk->capacity = grown_capacity; walk->heap = 1;
    }
    walk->seen[walk->count++] = (channel_witness_state){param, arg, invariant};
    if (param->kind == TCS_NAMED) {
        if (!name_eq(param->name, param->namelen, pin->name, pin->len) ||
            (!invariant && !sem_has_channel(arg))) return;
        if (!pin->type && arg && arg->kind != TCS_ANY && arg->kind != TCS_ERROR) pin->type = arg;
        walk->found = 1;
        return;
    }
    invariant |= inference_channel_type(param);
    if (!invariant && param->kind == TCS_NULLABLE && arg && arg->kind != TCS_NULLABLE) {
        infer_channel_witness_visit(param->elem, arg, pin, 0, walk);
        return;
    }
    int paired = arg && param->kind == arg->kind &&
        (param->kind != TCS_NOMINAL || param->decl == arg->decl ||
         (inference_channel_type(param) && inference_channel_type(arg)));
    infer_channel_witness_visit(param->elem, paired ? arg->elem : NULL, pin, invariant, walk);
    for (int i = 0; i < param->nmembers; i++)
        infer_channel_witness_visit(param->members[i], paired && i < arg->nmembers ? arg->members[i] : NULL, pin, invariant, walk);
    return;
out_of_memory:
    fprintf(stderr, "typec: out of memory (channel inference witnesses)\n");
    abort();
}

/* Collect one generic's invariant witness; recursive declarations remain finite nominal backedges.
 * With no argument, the same walk identifies parameters that must retain contextual checking. */
static int infer_channel_witness(tc_sem *param, tc_sem *arg, tc_gbind *pin, int invariant) {
    channel_witness_state local[32];
    channel_witness_walk walk = {local, 0, 32, 0, 0};
    infer_channel_witness_visit(param, arg, pin, invariant, &walk);
    if (walk.heap) free(walk.seen);
    return walk.found;
}

/* `xs: T[]` from a read-only array: what it reads is const, so T is. */
static void const_element_bind(tc_check *cc, tc_sem *param, tc_gbind *binds, int nb) {
    while (param && (param->kind == TCS_NULLABLE || param->kind == TCS_ARRAY)) {
        int array = param->kind == TCS_ARRAY;
        param = param->elem;
        if (!array || param->kind != TCS_NAMED) continue;
        for (int g = 0; g < nb; g++)
            if (binds[g].type && name_eq(param->name, param->namelen, binds[g].name, binds[g].len))
                binds[g].type = tc_sem_const(cc->sem, binds[g].type);
    }
}

/* `arg` as the instance of `target` it declares among its supertypes, or NULL. */
static tc_sem *declared_super(tc_check *cc, tc_sem *arg, tc_decl *target, int depth) {
    if (!arg || arg->kind != TCS_NOMINAL || depth > 16) return NULL;
    if (arg->decl == target) return arg;
    tc_decl *d = (tc_decl *)arg->decl;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->nsupers == 0) return NULL;
    tc_scope *s = tc_scope_new(cc->scratch, decl_home_scope(cc, d));
    bind_generics(cc, s, d->generics, d->ngenerics);
    tc_binds b; tc_binds_of_v(&b, d, arg);
    tc_sem *found = NULL;
    const char *prev = enter_decl_src(cc, d);
    for (int i = 0; i < d->aliased->nsupers && !found; i++)
        found = declared_super(cc, tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, s, d->aliased->supers[i]), b.p, b.n), target, depth + 1);
    leave_decl_src(cc, prev);
    tc_binds_free(&b);
    return found;
}

/* The argument type inference reads: a class facing an interface parameter reads as that interface. */
tc_sem *generic_witness(tc_check *cc, tc_sem *param, tc_sem *arg) {
    if (param->kind == TCS_NULLABLE) param = param->elem;
    if (param->kind != TCS_NOMINAL || param->nmembers == 0 || arg->kind != TCS_NOMINAL || param->decl == arg->decl) return arg;
    tc_sem *found = declared_super(cc, arg, (tc_decl *)param->decl, 0);
    return found ? found : arg;
}

void generic_infer_binds(tc_check *cc, tc_expr *e, tc_sem **members, int nmembers,
                                tc_sem **at, int na, tc_gbind *binds, int nb, int nexplicit,
                                unsigned *skip_mask) {
    for (int i = 0; i < na && i < nmembers; i++) {
        if (e->list && i < e->nlist && e->list[i] && e->list[i]->rest_comp && e->list[i]->nlist == 0) continue;   /* a rest component with no group: no evidence */
        tc_unify(members[i], generic_witness(cc, members[i], at[i]), binds, nb); unify_struct_literal(cc, members[i], at[i], binds, nb);
        if (sem_readonly(at[i])) const_element_bind(cc, members[i], binds, nb);
    }
    /* Still open because the witness is the ENCLOSING body's own generic (`ys: U[]`): bind
     * SYMBOLICALLY, so the result reads `U` (resolved per instantiation) rather than leaking the
     * callee's parameter name — which an enclosing `Box<T>` substitution captured as its own T. */
    for (int g = 0; g < nb; g++) if (!binds[g].type) { for (int i = 0; i < na && i < nmembers; i++) {
        if (e->list && i < e->nlist && e->list[i] && e->list[i]->rest_comp && e->list[i]->nlist == 0) continue;
        tc_unify_symbolic(members[i], generic_witness(cc, members[i], at[i]), binds, nb); } break; }
    *skip_mask = 0;                                              /* bit g: already reported inference failure */
    for (int g = 0; g < nb; g++) {
        if (g < nexplicit) continue;                             /* explicit type arg → no inference conflict */
        tc_sem *lub = NULL, *named_wit = NULL; int bad = 0, lenient = 0, nempty = 0, nlit = 0;
        unsigned char *unused = NULL;
        for (int i = 0; i < na && i < nmembers; i++) {           /* pass 1: LUB of the non-literal args */
            tc_sem *pm = members[i], *wit = at[i];
            if (pm->kind == TCS_NULLABLE) {
                pm = pm->elem;
                if (wit->kind == TCS_NULL) continue;
                if (wit->kind == TCS_NULLABLE) wit = wit->elem;
            }
            if (pm->kind != TCS_NAMED || pm->namelen != binds[g].len ||
                memcmp(pm->name, binds[g].name, (size_t)binds[g].len) != 0) continue;
            if (is_int_literal(e->list[i]) || is_float_literal(e->list[i])) { nlit++; continue; }   /* literals handled in pass 2 */
            if (untyped_empty(e->list[i])) { nempty++; continue; }                      /* spec 3.4.4: `[]` takes the others' type */
            if (wit->kind == TCS_ANY || wit->kind == TCS_NAMED || wit->kind == TCS_ERROR) {
                TC_LENIENT("witness type argument is any/NAMED/error");
                if (wit->kind == TCS_NAMED && !named_wit) named_wit = wit;   /* still a TYPE — see pass 2 */
                lenient = 1; continue;
            }
            if (!lub) lub = wit;
            else {
                tc_sem *common = join_more_types(cc, lub, wit, &unused, NULL);
                if (common->kind == TCS_ERROR) {
                    tc_sem *nominal = join_nominals(cc, lub, wit);
                    if (!nominal) { bad = 1; break; }
                    common = nominal;
                }
                lub = common;
            }
        }
        /* Pass 2: an int literal can't adapt to a non-numeric T. When EVERY non-literal witness was
         * an enclosing PARAMETER there is no LUB — but the parameter is still the type the literal
         * has to fit. `fn outer<U>(u: U) { f(u, 42) }` against `fn f<T>(a: T, b: T)` has to hold
         * for every U, and 42 does not fit an arbitrary one. Without this the literal was compared
         * with nothing at all and the call was accepted; the reference rejects it. */
        /* An enclosing PARAMETER and a concrete type cannot both be T. `fn outer<U>(u: U)` calling
         * `f(u, 1i)` on `fn f<T>(a: T, b: T)` unifies T with both `U` and `int`, and the call has
         * to hold for EVERY U — so it only type-checks if U happens to be int, which nothing
         * guarantees. The concrete witness used to win silently and the parameter was dropped. */
        if (!bad && lub && named_wit) bad = 1;
        tc_sem *fit = lub ? lub : named_wit;
        if (!bad && fit && !is_num(fit->kind) && fit->kind != TCS_ERROR)
            for (int i = 0; i < na && i < nmembers; i++) {
                tc_sem *pm = members[i];
                if (pm->kind != TCS_NAMED || pm->namelen != binds[g].len ||
                    memcmp(pm->name, binds[g].name, (size_t)binds[g].len) != 0) continue;
                if (!is_int_literal(e->list[i]) && !is_float_literal(e->list[i])) continue;
                /* Against an enclosing PARAMETER, ask directly rather than through assignability:
                 * `assignable_ctx(42, U)` answers YES for any NAMED target — the
                 * "unsubstituted parameter matches anything" wildcard — so routing this through it
                 * checked nothing. A bare literal cannot fit an
                 * arbitrary U, and the call has to hold for every U. */
                if (fit->kind == TCS_NAMED) { bad = 1; break; }
                if (!assignable_ctx(cc, e->list[i], at[i], fit)) { bad = 1; break; }
            }
        for (int i = 0; nempty && !bad && lub && !lenient && i < na && i < nmembers; i++) {
            tc_sem *pm = members[i]->kind == TCS_NULLABLE ? members[i]->elem : members[i];
            if (pm->kind != TCS_NAMED || !name_eq(pm->name, pm->namelen, binds[g].name, binds[g].len) || !untyped_empty(e->list[i])) continue;
            if (!assignable_ctx(cc, e->list[i], at[i], members[i]->kind == TCS_NULLABLE ? tc_sem_nullable(cc->sem, lub) : lub)) bad = 1;
        }
        if (nempty && nlit && !lub && !named_wit && !lenient) bad = 1;              /* `[]` and a number: no common type */
        if (nempty && !bad && !lub && !named_wit && !lenient && !(cc->expect_node == (const void *)e && cc->expect_type))
            for (int i = 0; i < na && i < nmembers; i++) {
                tc_sem *pm = members[i]->kind == TCS_NULLABLE ? members[i]->elem : members[i];
                if (pm->kind != TCS_NAMED || !name_eq(pm->name, pm->namelen, binds[g].name, binds[g].len) || !untyped_empty(e->list[i])) continue;
                diag(cc, untyped_empty(e->list[i]), TC_RULE_LITERAL_UNTYPED_EMPTY_ARRAY, "an empty array literal has no type here: no other argument gives '%.*s' one", binds[g].len, binds[g].name);
                binds[g].type = P(cc, TCS_ERROR);                /* and no `never[]` either */
                break;
            }
        if (bad) diag(cc, e, TC_RULE_GENERIC_CANNOT_INFER, "cannot infer a common type for generic parameter '%.*s'", binds[g].len, binds[g].name);
        if (bad && g < 32) *skip_mask |= 1u << g;
        if (!bad && !lenient && lub && lub->kind != TCS_ERROR) {   /* rule 3: witnesses → LUB, bare-only */
            int structural = 0;
            for (int i = 0; i < nmembers && !structural; i++)
                structural = sem_mentions_named_structurally(members[i], binds[g].name, binds[g].len, 0);
            if (!structural) binds[g].type = lub;
        }
    }
    for (int g = 0; g < nb; g++) {
        tc_gbind pin = { .name = binds[g].name, .len = binds[g].len, .type = NULL };
        int invariant = 0, direct_only = 1;
        for (int i = 0; i < na && i < nmembers; i++)
            if (infer_channel_witness(members[i], at[i], &pin, 0)) {
                invariant = 1;
                const tc_sem *direct = members[i]->kind == TCS_NULLABLE ? members[i]->elem : members[i];
                if (direct->kind != TCS_NAMED) direct_only = 0;
            }
        if (!invariant || (direct_only && g < 32 && ((*skip_mask >> g) & 1u))) continue;
        if (g >= nexplicit && pin.type) binds[g].type = pin.type;
        if (g < 32) *skip_mask &= ~(1u << g);
    }
    /* Spec 2.9.10: `[]` given to a parameter such as `T[]` names no element type. When nothing else
     * gives `T` one, neither another argument nor the type the call's result is expected to have,
     * the literal has no type [`literal.untyped-empty-array`]. */
    int expected = cc->expect_node == (const void *)e && cc->expect_type;
    for (int g = nexplicit; g < nb && !expected; g++) {
        if (g < 32 && ((*skip_mask >> g) & 1u)) continue;
        if (binds[g].type && binds[g].type->kind != TCS_NEVER) continue;
        for (int i = 0; i < na && i < nmembers; i++) {
            tc_sem *pm = members[i]->kind == TCS_NULLABLE ? members[i]->elem : members[i];
            tc_expr *empty = untyped_empty(e->list[i]);
            if (pm->kind == TCS_NAMED || !empty || empty->rest_comp || !sem_mentions_named_structurally(members[i], binds[g].name, binds[g].len, 0)) continue;
            diag(cc, untyped_empty(e->list[i]), TC_RULE_LITERAL_UNTYPED_EMPTY_ARRAY, "an empty array literal has no type here: nothing gives '%.*s' one", binds[g].len, binds[g].name);
            binds[g].type = P(cc, TCS_ERROR);
            break;
        }
    }
}

/* Recheck substituted parameters with scoped evidence; callable and channel contracts
 * cannot bypass validation through unresolved inference or lambda shortcuts. */
void generic_recheck_args(tc_check *cc, tc_expr *e, tc_sem *sig,
                                 tc_sem **at, int na, tc_gbind *binds, int nb, unsigned skip_mask) {
    tc_sem **members = sig->members; int nmembers = sig->nmembers;
    unsigned invariant_mask = 0;
    for (int g = 0; g < nb && g < 32; g++) {
        tc_gbind pin = { .name = binds[g].name, .len = binds[g].len, .type = NULL };
        for (int i = 0; i < na && i < nmembers; i++)
            if (infer_channel_witness(members[i], at[i], &pin, 0)) invariant_mask |= 1u << g;
    }
    for (int i = 0; i < na && i < nmembers; i++) {
        tc_expr *arg = e->list[i];
        if (!arg) continue;
        tc_sem *pt = tc_subst(cc->sem, members[i], binds, nb);
        int invariant = sem_has_channel(pt);
        int contract = pt->contains_function || at[i]->contains_function;
        for (int g = 0; g < nb && g < 32 && !invariant; g++) {
            tc_gbind pin = { .name = binds[g].name, .len = binds[g].len, .type = NULL };
            if (((invariant_mask >> g) & 1u) && infer_channel_witness(members[i], NULL, &pin, 1)) invariant = 1;
        }
        if (arg->kind == TC_E_LAMBDA && !invariant && !contract) continue;
        int skip = 0;                                            /* only params touching already reported inference failures */
        for (int g = 0; g < nb && g < 32 && !skip; g++)
            if ((skip_mask >> g) & 1u) skip = sem_mentions_named(members[i], binds[g].name, binds[g].len, 0);
        const tc_sem *direct = members[i]->kind == TCS_NULLABLE ? members[i]->elem : members[i];
        if (skip && direct->kind == TCS_NAMED) continue;
        if (skip && !invariant && !contract) continue;
        tc_sem *receiving = sem_readonly(at[i]) && !tc_sem_param_mut(sig, i) ? tc_sem_const(cc->sem, pt) : pt;
        if (!assignable_ctx(cc, arg, at[i], receiving))
            diag_general(cc, arg->line, arg->col, sem_readonly(at[i]) && tc_sem_param_mut(sig, i) ? TC_RULE_MUTABILITY_CONST_ARGUMENT : TC_RULE_TYPE_MISMATCH, "argument %d is not assignable to the instantiated parameter type", i + 1);
    }
}

/* Calls retain symbolic arguments; the post-body graph maps only the caller's own formals.
 * Each body-checking job owns its declaration's call list. */
void record_generic_call(tc_check *cc, tc_decl *callee, tc_gbind *binds, int nb, uint32_t line, uint32_t col) {
    tc_decl *cur = (tc_decl *)cc->cur_decl;
    if (!cur || cur->kind != TC_D_FN || cur->ngenerics == 0 || !callee || callee->kind != TC_D_FN || callee->ngenerics == 0) return;
    if (!cur->gcalls && cc->gcall_decls) {
        tc_decl *head = atomic_load_explicit(cc->gcall_decls, memory_order_relaxed);
        do cur->gcalls_next = head;
        while (!atomic_compare_exchange_weak_explicit(cc->gcall_decls, &head, cur,
                                                      memory_order_release, memory_order_relaxed));
    }
    if (cur->ngcalls == cur->gcalls_cap) {
        cur->gcalls_cap = cur->gcalls_cap ? cur->gcalls_cap * 2 : 4;
        cur->gcalls = realloc(cur->gcalls, sizeof(tc_gcall) * (size_t)cur->gcalls_cap);
        if (!cur->gcalls) abort();
    }
    tc_gcall *gc = &((tc_gcall *)cur->gcalls)[cur->ngcalls++];
    gc->callee = callee; gc->nargs = nb; gc->line = line; gc->col = col;
    gc->args = (tc_sem **)malloc(sizeof(tc_sem *) * (size_t)(nb > 0 ? nb : 1));
    if (!gc->args) abort();
    for (int g = 0; g < nb; g++) gc->args[g] = binds[g].type;
}

void release_generic_calls(tc_check *cc) {
    if (!cc->gcall_decls) return;
    tc_decl *d = atomic_exchange_explicit(cc->gcall_decls, NULL, memory_order_acquire);
    while (d) {
        tc_decl *next = d->gcalls_next;
        tc_gcall *calls = (tc_gcall *)d->gcalls;
        for (int c = 0; calls && c < d->ngcalls; c++) free(calls[c].args);
        free(d->gcalls); d->gcalls = NULL; d->ngcalls = d->gcalls_cap = 0;
        d->gcalls_next = NULL;
        d = next;
    }
}

typedef struct {
    int from, to, next, reverse, grows, site;
    uint32_t line, col;
} expansion_edge;

typedef struct {
    expansion_edge *edges;
    int count, capacity;
    int *heads, *reverse;
} expansion_graph;

typedef struct { tc_sem *type; unsigned modes; } expansion_mark;
typedef struct { tc_sem *type; int grows; } expansion_term;
typedef struct { const char *name; int len, node; } expansion_name;

static size_t expansion_hash(const tc_sem *type) {
    return ((uintptr_t)type >> 3) * (size_t)2654435761u;
}

/* A shared type is visited once for each growth state, without unfolding its graph. */
static int expansion_mark_new(expansion_mark **marks, size_t *cap, size_t *used,
                              tc_sem *type, int grows) {
    if (!*cap || (*used + 1) * 4 >= *cap * 3) {
        size_t nc = *cap ? *cap * 2 : 64;
        expansion_mark *next = calloc(nc, sizeof(*next));
        if (!next) abort();
        for (size_t i = 0; i < *cap; i++) if ((*marks)[i].type) {
            size_t at = expansion_hash((*marks)[i].type) & (nc - 1);
            while (next[at].type) at = (at + 1) & (nc - 1);
            next[at] = (*marks)[i];
        }
        free(*marks); *marks = next; *cap = nc;
    }
    size_t at = expansion_hash(type) & (*cap - 1);
    while ((*marks)[at].type && (*marks)[at].type != type) at = (at + 1) & (*cap - 1);
    if (!(*marks)[at].type) { (*marks)[at].type = type; (*used)++; }
    unsigned mode = grows ? 2u : 1u;
    if ((*marks)[at].modes & mode) return 0;
    (*marks)[at].modes |= mode;
    return 1;
}

static void expansion_add(expansion_graph *graph, int from, int to, int grows, int site, uint32_t line, uint32_t col) {
    if (graph->count == graph->capacity) {
        graph->capacity = graph->capacity ? graph->capacity * 2 : 32;
        graph->edges = realloc(graph->edges, sizeof(*graph->edges) * (size_t)graph->capacity);
        if (!graph->edges) abort();
    }
    int at = graph->count++;
    graph->edges[at] = (expansion_edge){from, to, graph->heads[from], graph->reverse[to], grows, site, line, col};
    graph->heads[from] = graph->reverse[to] = at;
}

/* `names`: the type parameters the calling body sees, each with its node. */
static void expansion_argument(expansion_graph *graph, const expansion_name *names, int nnames,
                                int target, tc_sem *type, int site, uint32_t line, uint32_t col) {
    if (!type || (type->kind != TCS_NAMED && !type->elem && !type->nmembers)) return;
    expansion_term *terms = NULL;
    int count = 0, capacity = 0;
    expansion_mark *marks = NULL;
    size_t mark_cap = 0, used = 0;
    expansion_term current = {type, 0};
    for (;;) {
        if (expansion_mark_new(&marks, &mark_cap, &used, current.type, current.grows)) {
            tc_sem *t = current.type;
            if (t->kind == TCS_NAMED) {
                for (int g = 0; g < nnames; g++)
                    if (name_eq(t->name, t->namelen, names[g].name, names[g].len))
                        expansion_add(graph, names[g].node, target, current.grows, site, line, col);
            } else {
                int grows = current.grows || t->kind != TCS_NULLABLE;
                int extra = t->nmembers + (t->elem != NULL);
                if (count + extra > capacity) {
                    capacity = capacity ? capacity : 32;
                    while (count + extra > capacity) capacity *= 2;
                    terms = realloc(terms, sizeof(*terms) * (size_t)capacity);
                    if (!terms) abort();
                }
                if (t->elem) terms[count++] = (expansion_term){t->elem, grows};
                for (int i = 0; i < t->nmembers; i++) terms[count++] = (expansion_term){t->members[i], grows};
            }
        }
        if (!count) break;
        current = terms[--count];
    }
    free(terms); free(marks);
}

/* Iterative Kosaraju passes keep graph depth off the C stack. */
static int *expansion_components(const expansion_graph *graph, int nodes, int *ncomponents) {
    int *component = malloc(sizeof(*component) * (size_t)nodes);
    int *order = malloc(sizeof(*order) * (size_t)nodes);
    int *stack = malloc(sizeof(*stack) * (size_t)nodes);
    int *next = malloc(sizeof(*next) * (size_t)nodes);
    unsigned char *seen = calloc((size_t)nodes, 1);
    if (!component || !order || !stack || !next || !seen) abort();
    int norder = 0;
    for (int root = 0; root < nodes; root++) {
        if (seen[root]) continue;
        int top = 0;
        stack[0] = root; next[0] = graph->heads[root]; seen[root] = 1;
        while (top >= 0) {
            int edge = next[top];
            if (edge < 0) { order[norder++] = stack[top--]; continue; }
            next[top] = graph->edges[edge].next;
            int target = graph->edges[edge].to;
            if (seen[target]) continue;
            seen[target] = 1;
            stack[++top] = target; next[top] = graph->heads[target];
        }
    }
    for (int i = 0; i < nodes; i++) component[i] = -1;
    int nc = 0;
    for (int i = norder - 1; i >= 0; i--) {
        int root = order[i];
        if (component[root] >= 0) continue;
        int count = 1; stack[0] = root; component[root] = nc;
        while (count) {
            int node = stack[--count];
            for (int edge = graph->reverse[node]; edge >= 0; edge = graph->edges[edge].reverse) {
                int source = graph->edges[edge].from;
                if (component[source] >= 0) continue;
                component[source] = nc; stack[count++] = source;
            }
        }
        nc++;
    }
    free(order); free(stack); free(next); free(seen);
    *ncomponents = nc;
    return component;
}

/* Whose type parameters a node is: a function's (`method` NULL), a type's own (`decl` a type,
 * `method` NULL: shared by all its methods, as every instance of the type has them all), or a
 * method's own. */
typedef struct {
    const tc_decl *decl;
    const tc_method *method;
    int base;
} expansion_owner;

/* One type argument of one use: `caller` (and `caller_type`, a method's type, or -1) sees the
 * names; `target`'s parameter `g` receives `type`. */
typedef struct {
    int caller, caller_type, target, g;
    tc_sem *type;
    uint32_t line, col;
} expansion_use;

typedef struct {
    expansion_owner *owners;
    int nowners, owner_cap;
    expansion_use *uses;
    int nuses, use_cap;
} expansion_walk;

static const tc_generic *owner_generics(const expansion_owner *o, int *n) {
    if (o->method) { *n = o->method->ngenerics; return o->method->generics; }
    *n = o->decl->ngenerics;
    return o->decl->generics;
}

static int expansion_owner_of(expansion_walk *w, const tc_decl *decl, const tc_method *method) {
    for (int i = 0; i < w->nowners; i++)
        if (w->owners[i].decl == decl && w->owners[i].method == method) return i;
    if (w->nowners == w->owner_cap) {
        w->owner_cap = w->owner_cap ? w->owner_cap * 2 : 32;
        w->owners = realloc(w->owners, sizeof(*w->owners) * (size_t)w->owner_cap);
        if (!w->owners) abort();
    }
    w->owners[w->nowners] = (expansion_owner){decl, method, 0};
    return w->nowners++;
}

static int expansion_owner_at(const expansion_walk *w, int node) {
    int owner = 0;
    while (owner + 1 < w->nowners && w->owners[owner + 1].base <= node) owner++;
    return owner;
}

static void expansion_use_add(expansion_walk *w, int caller, int caller_type, int target, int g, tc_sem *type, uint32_t line, uint32_t col) {
    if (!type) return;
    if (w->nuses == w->use_cap) {
        w->use_cap = w->use_cap ? w->use_cap * 2 : 64;
        w->uses = realloc(w->uses, sizeof(*w->uses) * (size_t)w->use_cap);
        if (!w->uses) abort();
    }
    w->uses[w->nuses++] = (expansion_use){caller, caller_type, target, g, type, line, col};
}

/* An instance a generic body creates (tc_check_instances_edges). A function's call of a function
 * comes from the recorded calls instead, which also see namespace-qualified calls. */
static void expansion_instance_use(void *ctx, const tc_decl *caller, const tc_method *caller_method, uint32_t line, uint32_t col,
                                   const tc_decl *original, const tc_method *method, tc_sem *const *args, int nargs) {
    expansion_walk *w = ctx;
    if (!method && !caller_method) return;
    int from = expansion_owner_of(w, caller, caller_method);
    int from_type = caller_method ? expansion_owner_of(w, caller, NULL) : -1;
    int nclass = method ? original->ngenerics : 0;
    int to_type = method ? expansion_owner_of(w, original, NULL) : -1;
    int to = expansion_owner_of(w, original, method);
    for (int g = 0; g < nargs; g++)
        if (g < nclass) expansion_use_add(w, from, from_type, to_type, g, args[g], line, col);
        else expansion_use_add(w, from, from_type, to, g - nclass, args[g], line, col);
}

/* Every function declaration of the module, including namespaces. */
static void collect_fns(expansion_walk *w, tc_decl **decls, int n) {
    for (int i = 0; i < n; i++) {
        tc_decl *d = decls[i];
        if (!d) continue;
        if (d->kind == TC_D_FN) expansion_owner_of(w, d, NULL);
        else if (d->kind == TC_D_NAMESPACE) collect_fns(w, d->subdecls, d->nsubdecls);
    }
}

void check_expanding_chains(tc_check *cc, tc_module *m) {
    expansion_walk w = {0};
    collect_fns(&w, m->decls, m->ndecls);
    tc_check_instances_edges(cc, m, expansion_instance_use, &w);
    for (int i = 0; i < w.nowners; i++) {
        const tc_decl *d = w.owners[i].decl;
        if (w.owners[i].method || d->kind != TC_D_FN) continue;
        tc_gcall *calls = d->gcalls;
        for (int c = 0; c < d->ngcalls; c++) {
            int to = expansion_owner_of(&w, calls[c].callee, NULL);
            for (int g = 0; g < calls[c].nargs; g++)
                expansion_use_add(&w, i, -1, to, g, calls[c].args[g], calls[c].line, calls[c].col);
        }
    }
    int nodes = 0;
    for (int i = 0; i < w.nowners; i++) {
        int n; owner_generics(&w.owners[i], &n);
        w.owners[i].base = nodes; nodes += n;
    }
    if (nodes) {
        expansion_graph graph = {0};
        graph.heads = malloc(sizeof(*graph.heads) * (size_t)nodes);
        graph.reverse = malloc(sizeof(*graph.reverse) * (size_t)nodes);
        if (!graph.heads || !graph.reverse) abort();
        for (int i = 0; i < nodes; i++) graph.heads[i] = graph.reverse[i] = -1;
        for (int u = 0; u < w.nuses; u++) {
            expansion_use *use = &w.uses[u];
            int ntarget; owner_generics(&w.owners[use->target], &ntarget);
            if (use->g >= ntarget) continue;
            expansion_name names[TC_MAX_GENERICS * 2];
            int nnames = 0;
            int seen[2] = {use->caller, use->caller_type};
            for (int k = 0; k < 2; k++) {
                if (seen[k] < 0) continue;
                int n; const tc_generic *gs = owner_generics(&w.owners[seen[k]], &n);
                for (int g = 0; g < n && nnames < TC_MAX_GENERICS * 2; g++)
                    names[nnames++] = (expansion_name){gs[g].name, gs[g].namelen, w.owners[seen[k]].base + g};
            }
            expansion_argument(&graph, names, nnames, w.owners[use->target].base + use->g, use->type, use->caller, use->line, use->col);
        }
        int nc = 0;
        int *component = expansion_components(&graph, nodes, &nc);
        unsigned char *expanding = calloc((size_t)nc, 1);
        if (!expanding) abort();
        void *saved_decl = cc->cur_decl;
        for (int i = 0; i < graph.count; i++) {
            expansion_edge *edge = &graph.edges[i];
            if (!edge->grows || component[edge->from] != component[edge->to]) continue;
            expanding[component[edge->from]] = 1;
            int target = expansion_owner_at(&w, edge->to), reported = 0;
            for (int k = 0; k < graph.count && !reported; k++) {
                const expansion_edge *other = &graph.edges[k];
                reported = k != i && other->grows && component[other->from] == component[other->to] && other->site == edge->site &&
                           other->line == edge->line && expansion_owner_at(&w, other->to) == target &&
                           (other->col < edge->col || (other->col == edge->col && k < i));
            }
            if (reported) continue;
            const expansion_owner *to = &w.owners[target];
            int n; const tc_generic *gs = owner_generics(to, &n);
            const tc_generic *grown = &gs[edge->to - to->base];
            const expansion_owner *site = &w.owners[edge->site];
            cc->cur_decl = (void *)(site->method && site->method->lexical_owner ? site->method->lexical_owner : site->decl);
            diag_at(cc, edge->line, edge->col, TC_RULE_GENERIC_EXPANDING_INSTANTIATION,
                    "this call needs an instance of '%.*s' whose type argument '%.*s' grows at each call: the instances never end",
                    to->method ? to->method->namelen : to->decl->namelen, to->method ? to->method->name : to->decl->name,
                    grown->namelen, grown->name);
        }
        for (int i = 0; i < w.nowners; i++) {
            expansion_owner *o = &w.owners[i];
            int n; owner_generics(o, &n);
            for (int g = 0; g < n; g++)
                if (expanding[component[o->base + g]]) { tc_check_instance_refuse(cc, o->decl, o->method); break; }
        }
        cc->cur_decl = saved_decl;
        free(expanding); free(component); free(graph.heads); free(graph.reverse); free(graph.edges);
    }
    for (int i = 0; i < w.nowners; i++) {
        tc_decl *f = (tc_decl *)w.owners[i].decl;
        if (w.owners[i].method || f->kind != TC_D_FN || !f->gcalls) continue;
        tc_gcall *calls = (tc_gcall *)f->gcalls;
        for (int c = 0; c < f->ngcalls; c++) free(calls[c].args);
        free(f->gcalls); f->gcalls = NULL; f->ngcalls = f->gcalls_cap = 0;
    }
    free(w.owners); free(w.uses);
    release_generic_calls(cc);
}

/* Stamp the call node with the resolved type arguments (declaration order; NULL = unbound) so
 * codegen monomorphizes from the checker's answer instead of re-inferring. */
void stamp_call_targs(tc_check *cc, tc_expr *e, tc_gbind *binds, int nb) {
    e->ntargs = nb;
    e->targs = nb > 0 ? (void **)tc_arena_alloc(cc->scratch, sizeof(void *) * (size_t)nb) : NULL;   /* per-thread arena; retained past the check  */
    for (int g = 0; g < nb; g++) {
        tc_sem *t = binds[g].type;
        /* `any`/error are not answers: an operator-constraint result evaluated over a still-open T
         * yields them, and codegen would mint an `$X` (never) body from one. Leave the slot open so
         * codegen infers from the instantiation's own argument types instead. */
        if (t && (t->kind == TCS_ANY || t->kind == TCS_ERROR)) t = NULL;
        e->targs[g] = t;
    }
}

/* Parametricity for a generic-method *return*: a value must *be* the declared type for every
 * instantiation, so a concrete type cannot satisfy a bare generic `T` (`-> Pair<T>` may not
 * return `{first: "x"}`). Only NAMED-target positions are stricter than usual; non-generic
 * positions delegate to assignable_ctx, preserving the normal leniency. */
int strict_generic_ret(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *to) {
    if (to->kind == TCS_NAMED)                            /* a type parameter is only itself: no concrete value, no other parameter */
        return (from->kind == TCS_NAMED && name_eq(from->name, from->namelen, to->name, to->namelen)) ||
               from->kind == TCS_ANY || from->kind == TCS_NEVER || from->kind == TCS_ERROR;
    if (!sem_has_named(to, 0)) return assignable_ctx(cc, e, from, to);   /* no generic to be strict about */
    if (from->kind == TCS_ANY || from->kind == TCS_NEVER || from->kind == TCS_ERROR) return 1;
    if (to->kind == TCS_ARRAY && from->kind == TCS_ARRAY) return strict_generic_ret(cc, NULL, from->elem, to->elem);
    if (to->kind == TCS_NULLABLE) return from->kind == TCS_NULL || strict_generic_ret(cc, NULL, from->kind == TCS_NULLABLE ? from->elem : from, to->elem);
    /* A narrowed variant exposes only its selected fields, even in a generic return. */
    if (from->kind == TCS_NOMINAL && from->ctor && to->kind == TCS_NOMINAL)
        return assignable_ctx(cc, e, from, to);
    /* Compare the whole callable so input variance uses conversion-free scoped proof. */
    if (to->kind == TCS_FUNCTION) return assignable_ctx(cc, NULL, from, to);
    if (to->kind == TCS_STRUCT && from->kind == TCS_STRUCT) {
        int literal = e && e->kind == TC_E_STRUCT;
        if (literal ? from->nmembers != to->nmembers : from->nmembers < to->nmembers) return 0;
        for (int i = 0; i < to->nmembers; i++) {
            int ok = 0;
            for (int j = literal ? 0 : i; j < (literal ? from->nmembers : i + 1); j++)
                if (name_eq(from->fnames[j], from->fnamelens[j], to->fnames[i], to->fnamelens[i]))
                    { ok = strict_generic_ret(cc, NULL, from->members[j], to->members[i]); break; }
            if (!ok) return 0;
        }
        return 1;
    }
    if ((to->kind == TCS_NOMINAL || to->kind == TCS_TUPLE) && from->kind == to->kind &&
        (to->kind != TCS_NOMINAL || to->decl == from->decl) && to->nmembers == from->nmembers) {
        for (int i = 0; i < to->nmembers; i++)
            if (!strict_generic_ret(cc, NULL, from->members[i], to->members[i])) return 0;
        return 1;
    }
    if (to->kind == TCS_NOMINAL && from->kind == TCS_STRUCT) {
        tc_decl *nd = (tc_decl *)to->decl;
        if (nd && nd->kind == TC_D_TYPE && nd->aliased && nd->aliased->kind == TC_T_STRUCT) {
            tc_gbind gb[16]; int nb = nd->ngenerics > 16 ? 16 : nd->ngenerics;
            tc_scope *home = tc_scope_new(cc->scratch, decl_home_scope(cc, nd));
            for (int g = 0; g < nd->ngenerics; g++) tc_scope_add(home, TC_SYM_GENERIC, nd->generics[g].name, nd->generics[g].namelen, NULL);
            for (int g = 0; g < nb; g++) { gb[g].name = nd->generics[g].name; gb[g].len = nd->generics[g].namelen; gb[g].type = (g < to->nmembers) ? to->members[g] : NULL; }
            const char *previous = enter_decl_src(cc, nd);
            tc_sem *ex = tc_subst(cc->sem, tc_lower_type_scoped(cc->sem, home, nd->aliased), gb, nb);
            leave_decl_src(cc, previous);
            if (ex->kind == TCS_STRUCT) return strict_generic_ret(cc, e, from, ex);
        }
    }
    return assignable_ctx(cc, e, from, to);
}
