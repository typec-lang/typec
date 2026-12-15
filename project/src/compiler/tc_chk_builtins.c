/**
 * tc_chk_builtins.c - The builtin prototype surfaces — the closed method sets of array, string, coroutine, channel and
 * process, compiled from the `builtins` .tc sources embedded at build time, plus the FFI externs
 * they call through. The only module that knows those files exist.
 */
#include "tc_chk.h"
#include "tc_builtins_gen.h"   /* the builtins .tc sources, embedded at build time */

/* String builtin signatures now come from builtins/string.tc — see the builtin
 * prototype section below member resolution. */
/* Per-receiver intrinsic name lists (methods AND properties) — keep in sync with
 * tc_codegen.c's lowerings (the array/coroutine branches, str_unary_sub / str_binary_sub). */
static const char *arr_intrinsics[] = { "length", "push", "pop", "resize", "slice", "insert",
                                        "remove", "concat", "copyFrom", "indexOf", "contains" };
static const char *coro_intrinsics[] = { "alive" };
static const char *chan_intrinsics[] = { "send", "trySend", "recv", "tryRecv",
                                         "close", "getSender", "getReceiver" };
static const char *proc_intrinsics[] = { "await", "tryAwait", "kill", "getError", "notify",
                                         "pid" };
static const char *str_intrinsics[] = {
    "length", "bytesLength", "toLowerCase", "toUpperCase", "capitalize", "trim",
    "trimStart", "trimEnd", "isEmpty", "isBlank", "reverse", "clone", "bytes", "toInt",
    "toUInt", "toFloat", "toBool", "hashCode", "isValidUtf8", "swapCase", "toTitleCase",
    "isAlpha", "isDigit", "isNumeric", "isAlphaNumeric", "isLowerCase", "isUpperCase",
    "isSpace", "isAscii", "isPrintable", "splitByWords", "charAt", "charCodeAt", "at",
    "byteAt", "indexOf", "lastIndexOf", "contains", "startsWith", "endsWith", "split",
    "repeat", "compareTo", "count", "remove", "substr", "truncate", "padStart",
    "padEnd", "join", "cstr", "cat" };

/* Find a method `nm` in a `prototype <typename> { … }` block (matched by type name), and the block
 * in `*pd` when asked; NULL if none. `want_np` >= 0 selects the overload a call with that many
 * arguments reaches (its parameters without a default, up to all of them) — one symbol can carry
 * both a unary and a binary form (`fn -()` and `fn -(o: Iv)`), and matching on name alone returns
 * whichever was declared first. -1 keeps the name-only behaviour. */
static tc_method *proto_find(tc_check *cc, const tc_sem *recv, const char *nm, int nl, int want_np, tc_decl **pd) {
    const tc_decl *td = recv && (recv->kind == TCS_STRUCT || recv->kind == TCS_NOMINAL) && recv->name ? recv->decl : NULL;
    if (!cc->module || !td || td->kind != TC_D_TYPE || !td->name) return NULL;
    for (int i = 0; i < cc->module->ndecls; i++) {
        tc_decl *d = cc->module->decls[i];
        if (!d || d->kind != TC_D_PROTOTYPE || d->namelen != td->namelen || memcmp(d->name, td->name, (size_t)td->namelen) != 0) continue;
        if (proto_target_decl(cc, d) != td) continue;
        for (int k = 0; k < d->nmethods; k++) {
            tc_method *me = &d->methods[k];
            if (!tc_method_answers_to(me, nm, nl)) continue;
            if (want_np >= 0) {
                int req = 0;
                for (int p = 0; p < me->nparams; p++) if (!me->params[p].def) req++;
                if (want_np < req || want_np > me->nparams) continue;
            }
            if (pd) *pd = d;
            return me;
        }
    }
    return NULL;
}

tc_method *builtin_proto_decl(tc_check *cc, const char *proto, int plen, const char *nm, int nl) {
    if (!cc->builtins) load_builtins(cc);
    for (int i = 0; cc->builtins && i < cc->builtins->ndecls; i++) {
        tc_decl *d = cc->builtins->decls[i];
        if (!d || d->kind != TC_D_PROTOTYPE || d->namelen != plen || memcmp(d->name, proto, (size_t)plen) != 0) continue;
        for (int k = 0; k < d->nmethods; k++)
            if (tc_method_answers_to(&d->methods[k], nm, nl)) return &d->methods[k];
    }
    return NULL;
}

tc_method *proto_method_decl(tc_check *cc, const tc_sem *recv, const char *nm, int nl, int want_np) {
    return proto_find(cc, recv, nm, nl, want_np, NULL);
}

/* The prototype method's function sem type; NULL if none. */
tc_sem *proto_method_arity(tc_check *cc, const tc_sem *recv, const char *nm, int nl, int want_np) {
    tc_decl *d = NULL;
    tc_method *me = proto_find(cc, recv, nm, nl, want_np, &d);
    if (!me) return NULL;
    tc_sem *local_pr[64]; int n = me->nparams;
    tc_sem **pr = n <= 64 ? local_pr : malloc(sizeof(*pr) * (size_t)n);
    if (!pr) abort();
    for (int j = 0; j < n; j++)
        pr[j] = me->params[j].type ? lower_decl_type(cc, d, me->params[j].type) : tc_sem_prim(cc->sem, TCS_ANY);
    tc_sem *ret = me->ret ? lower_decl_type(cc, d, me->ret) : infer_method_ret(cc, d, me);   /* an unannotated body: its inferred result */
    const char *psrc = enter_decl_src(cc, d);
    tc_sem *sig = tc_lower_function_scoped(cc->sem, decl_home_scope(cc, d), me->params, pr, n, me->ret, ret, 0);
    leave_decl_src(cc, psrc);
    if (pr != local_pr) free(pr);
    tc_decl *target = proto_target_decl(cc, d);
    if (target && target->ngenerics == 0) {              /* `Self` is the prototype's struct; a generic one takes the receiver's arguments at the use */
        tc_type ref; memset(&ref, 0, sizeof ref);
        ref.kind = TC_T_NAME; ref.name = target->name; ref.namelen = target->namelen;
        tc_gbind self = { "Self", 4, lower_decl_type(cc, target, &ref) };
        sig = tc_subst(cc->sem, sig, &self, 1);
    }
    return sig;
}

tc_sem *proto_method_sig(tc_check *cc, tc_sem *recv, const char *nm, int nl, int want_np) {
    tc_sem *m = proto_method_arity(cc, recv, nm, nl, want_np);
    if (!m || recv->kind != TCS_NOMINAL) return m;
    tc_binds b; tc_binds_of_v(&b, (tc_decl *)recv->decl, recv);
    tc_gbind self = { "Self", 4, recv };
    m = tc_subst(cc->sem, tc_subst(cc->sem, m, b.p, b.n), &self, 1);
    tc_binds_free(&b);
    return m;
}

tc_sem *proto_method(tc_check *cc, const tc_sem *recv, const char *nm, int nl) {
    return proto_method_arity(cc, recv, nm, nl, -1);
}

/* Builtin nominal types (process/channel/coroutine/…) — sentinels live in tc_sem
 * (shared with lowering); the runtime/stdlib provides the real defs. */
tc_sem *builtin_nom(tc_check *cc, const tc_decl *sentinel, const char *name, int len, tc_sem **args, int nargs) {
    return tc_sem_nominal_g(cc->sem, (void *)sentinel, name, len, args, nargs);
}

static int name_in_list(const char *nm, int nl, const char **list, size_t n) {
    for (size_t j = 0; j < n; j++)
        if (name_eq(nm, nl, list[j], (int)strlen(list[j]))) return 1;
    return 0;
}

/* The `return ext.f(…)` call of a bodied builtin method, or NULL if the body doesn't
 * match that (the only supported) shape. */
tc_expr *tc_builtin_body_call(const tc_method *me) {
    tc_expr *r = me->body_expr;
    if (!r && me->body_block && me->body_block->kind == TC_S_BLOCK && me->body_block->nstmts == 1 &&
        me->body_block->stmts[0] && me->body_block->stmts[0]->kind == TC_S_RETURN)
        r = me->body_block->stmts[0]->expr;
    if (!r || r->kind != TC_E_CALL || !r->a || r->a->kind != TC_E_MEMBER ||
        !r->a->a || r->a->a->kind != TC_E_IDENT)
        return NULL;
    return r;
}

/* The extern block a bodied builtin targets (searched in the builtins module). */
tc_decl *tc_builtin_extern(tc_check *cc, const char *name, int len) {
    if (!cc->builtins) return NULL;
    for (int i = 0; i < cc->builtins->ndecls; i++) {
        tc_decl *d = cc->builtins->decls[i];
        if (d && d->kind == TC_D_EXTERN && d->namelen == len && memcmp(d->name, name, (size_t)len) == 0)
            return d;
    }
    return NULL;
}

void load_builtins(tc_check *cc) {
    /* one parse over the concatenated sources → one module holding every surface */
    size_t la = sizeof(tc_builtin_array_src) - 1, ls = sizeof(tc_builtin_string_src) - 1;
    size_t lc = sizeof(tc_builtin_coroutine_src) - 1, ln = sizeof(tc_builtin_concurrency_src) - 1;
    char *buf = (char *)tc_arena_alloc(cc->scratch, la + ls + lc + ln + 4);
    memcpy(buf, tc_builtin_array_src, la); buf[la] = '\n';
    memcpy(buf + la + 1, tc_builtin_string_src, ls); buf[la + 1 + ls] = '\n';
    memcpy(buf + la + 2 + ls, tc_builtin_coroutine_src, lc); buf[la + 2 + ls + lc] = '\n';
    memcpy(buf + la + 3 + ls + lc, tc_builtin_concurrency_src, ln); buf[la + 3 + ls + lc + ln] = '\0';
    tc_parser bp;
    tc_parser_init(&bp, cc->sem->arena, "builtins", buf, la + 3 + ls + lc + ln);
    cc->builtins = tc_parse_module(&bp);
    if (bp.errors)
        diag_at(cc, 1, 1, TC_RULE_TCE900, "internal: the builtins prototype files failed to parse");
    for (int i = 0; cc->builtins && i < cc->builtins->ndecls; i++) {
        tc_decl *d = cc->builtins->decls[i];
        if (!d || d->kind != TC_D_PROTOTYPE) continue;
        const char **ilist = NULL; size_t ni = 0;
        if (name_eq(d->name, d->namelen, "array", 5))     { ilist = arr_intrinsics;  ni = sizeof(arr_intrinsics)  / sizeof(arr_intrinsics[0]); }
        if (name_eq(d->name, d->namelen, "string", 6))    { ilist = str_intrinsics;  ni = sizeof(str_intrinsics)  / sizeof(str_intrinsics[0]); }
        if (name_eq(d->name, d->namelen, "coro", 4)) { ilist = coro_intrinsics; ni = sizeof(coro_intrinsics) / sizeof(coro_intrinsics[0]); }
        if (name_eq(d->name, d->namelen, "channel", 7) || name_eq(d->name, d->namelen, "sender", 6) ||
            name_eq(d->name, d->namelen, "receiver", 8) || name_eq(d->name, d->namelen, "inbox", 5))  { ilist = chan_intrinsics; ni = sizeof(chan_intrinsics) / sizeof(chan_intrinsics[0]); }
        if (name_eq(d->name, d->namelen, "process", 7))   { ilist = proc_intrinsics; ni = sizeof(proc_intrinsics) / sizeof(proc_intrinsics[0]); }
        if (!ilist) {
            diag_at(cc, d->line, d->col, TC_RULE_TCE900, "builtin receiver '%.*s' is not supported by this build", d->namelen, d->name);
            continue;
        }
        for (int k = 0; k < d->nmethods; k++) {
            tc_method *me = &d->methods[k];
            if (me->is_property || (!me->body_expr && !me->body_block)) {   /* property / body-less ⇒ opcode intrinsic must exist */
                if (!name_in_list(me->name, me->namelen, ilist, ni))
                    diag_at(cc, me->line, me->col, TC_RULE_TCE900,
                            "builtin '%.*s' is declared in builtins/%.*s.tc but has no lowering in this build",
                            me->namelen, me->name, d->namelen, d->name);
                continue;
            }
            tc_expr *call = tc_builtin_body_call(me);              /* bodied ⇒ `return ext.f(…)` against a known extern */
            tc_decl *ext = call ? tc_builtin_extern(cc, call->a->a->name, call->a->a->namelen) : NULL;
            int ord = -1;
            for (int mi = 0; ext && mi < ext->nmethods; mi++)
                if (name_eq(ext->methods[mi].name, ext->methods[mi].namelen, call->a->name, call->a->namelen)) { ord = mi; break; }
            if (!call || !ext || ord < 0)
                diag_at(cc, me->line, me->col, TC_RULE_TCE900,
                        "builtin '%.*s' has an unsupported body (must be a single `return <extern>.<fn>(…)`)",
                        me->namelen, me->name);
        }
    }
}

/* Pick the prototype method for a call: filter by name + arity, then disambiguate
 * same-arity twins (e.g. `indent(uint)` vs `indent(string)`) by param-kind match
 * against the argument types. NULL if the name exists at no matching arity (strict
 * arity — builtins have no default params) or not at all. */
tc_method *tc_builtin_method_pick(tc_check *cc, const char *proto, int plen,
                                  const char *nm, int nl, tc_sem **argsems, int nargs) {
    if (!cc->builtins) load_builtins(cc);
    if (!cc->builtins) return NULL;
    tc_method *arity_hit = NULL;
    for (int i = 0; i < cc->builtins->ndecls; i++) {
        tc_decl *d = cc->builtins->decls[i];
        if (!d || d->kind != TC_D_PROTOTYPE || d->namelen != plen || memcmp(d->name, proto, (size_t)plen) != 0) continue;
        for (int k = 0; k < d->nmethods; k++) {
            tc_method *me = &d->methods[k];
            if (me->is_property || !tc_method_answers_to(me, nm, nl)) continue;
            if (me->nparams != nargs) continue;
            if (!arity_hit) arity_hit = me;
            int kinds_ok = 1;                                      /* same-arity twins: prefer exact param kinds */
            for (int j = 0; j < nargs && kinds_ok; j++) {
                if (!me->params[j].type || !argsems || !argsems[j]) continue;
                tc_sem *pt = tc_lower_type_scoped(cc->sem, tc_scope_new(cc->scratch, NULL), me->params[j].type);
                if (pt && pt->kind != TCS_NAMED && argsems[j]->kind != pt->kind) kinds_ok = 0;
            }
            if (kinds_ok) return me;
        }
    }
    return arity_hit;
}

/* Lower a prototype method (or property) to its sem type, substituting the method's
 * generic parameter (the receiver's element type, by convention) with `elem`, and the
 * status names with the enums the resolved standard library module declares, or the compiler's
 * own status types when the program does not load it. The prototype's names are its own: they
 * resolve in an empty scope, so no declaration of the program can stand for one. */
tc_sem *lower_proto_method(tc_check *cc, tc_method *me, tc_sem *elem) {
    tc_gbind b[3]; int nb = 0;
    tc_scope *own = tc_scope_new(cc->scratch, NULL);
    tc_decl *cs = cc->module ? cc->module->std_chan_status : NULL, *ps = cc->module ? cc->module->std_proc_status : NULL;
    if (me->ngenerics > 0 && elem) {
        b[nb].name = me->generics[0].name; b[nb].len = me->generics[0].namelen; b[nb].type = elem; nb++;
    }
    b[nb].name = "ChannelStatus"; b[nb].len = 13;
    b[nb].type = cs ? tc_sem_nominal(cc->sem, cs, cs->name, cs->namelen) : builtin_nom(cc, &tc_b_chanstatus, "ChannelStatus", 13, NULL, 0); nb++;
    b[nb].name = "ProcessStatus"; b[nb].len = 13;
    b[nb].type = ps ? tc_sem_nominal(cc->sem, ps, ps->name, ps->namelen) : builtin_nom(cc, &tc_b_procstatus, "ProcessStatus", 13, NULL, 0); nb++;
    if (me->is_property) {
        tc_sem *t = me->ret ? tc_lower_type_scoped(cc->sem, own, me->ret) : P(cc, TCS_ANY);
        return tc_subst(cc->sem, t, b, nb);
    }
    tc_sem *local_pr[64]; int n = me->nparams;
    tc_sem **pr = n <= 64 ? local_pr : malloc(sizeof(*pr) * (size_t)n);
    if (!pr) abort();
    for (int j = 0; j < n; j++)
        pr[j] = me->params[j].type ? tc_lower_type_scoped(cc->sem, own, me->params[j].type) : P(cc, TCS_ANY);
    tc_sem *ret = me->ret ? tc_lower_type_scoped(cc->sem, own, me->ret) : P(cc, TCS_ANY);
    tc_sem *fn = tc_lower_function_scoped(cc->sem, own, me->params, pr, n, me->ret, ret, 0);
    if (pr != local_pr) free(pr);
    return tc_subst(cc->sem, fn, b, nb);
}

/* Resolve a member on a builtin receiver from its parsed prototype (first overload
 * for bare member access; calls re-pick by arity via tc_builtin_method_pick). */
tc_sem *builtin_proto_member(tc_check *cc, const char *proto, int plen,
                                    const char *nm, int nl, tc_sem *elem) {
    if (!cc->builtins) load_builtins(cc);
    if (!cc->builtins) return NULL;
    for (int i = 0; i < cc->builtins->ndecls; i++) {
        tc_decl *d = cc->builtins->decls[i];
        if (!d || d->kind != TC_D_PROTOTYPE || d->namelen != plen || memcmp(d->name, proto, (size_t)plen) != 0) continue;
        for (int k = 0; k < d->nmethods; k++) {
            tc_method *me = &d->methods[k];
            if (!tc_method_answers_to(me, nm, nl)) continue;
            return lower_proto_method(cc, me, elem);
        }
    }
    return NULL;
}
