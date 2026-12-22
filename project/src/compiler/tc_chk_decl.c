/**
 * tc_chk_decl.c - Declaration-grade checking: the whole-module pre-pass (every rule decidable before a body is
 * inferred, one `pre_check_*` per rule, plus the binding of top-level signatures), the per-declaration
 * body-phase entry, and the annotation walk each declaration's own types go through.
 */
#include "tc_chk.h"

/* forward declarations (module-local) */
static void stmt_find_sc_assign(tc_check *cc, tc_stmt *s, const char **names, int *lens, int n,
                                const char *cname, int clen, tc_rule code, const char *msg);
static void stmt_find_attr_ref(tc_check *cc, tc_stmt *s, const char **names, int *lens, int n);
static void force_namespace_memos(tc_check *cc, tc_scope *outer, tc_decl *ns);
static int body_expr_names(const tc_expr *e, const char *nm, int nl);
static int body_stmt_names(const tc_stmt *s, const char *nm, int nl);

tc_sem *fn_sig(tc_check *cc, tc_decl *d) {
    const char *psrc = enter_decl_src(cc, d);
    tc_scope *saved = cc->scope;
    if (!d->is_nested)
        cc->scope = tc_scope_decl_home(cc->scratch,
            cc->global_scope ? cc->global_scope : saved, saved, d);
    if (d->ngenerics) {
        cc->scope = tc_scope_new(cc->scratch, cc->scope);
        bind_generics(cc, cc->scope, d->generics, d->ngenerics);
    }
    tc_sem *local_pr[64];
    int n = d->nparams;
    tc_sem **pr = n <= 64 ? local_pr : malloc(sizeof(*pr) * (size_t)n);
    if (!pr) abort();
    for (int i = 0; i < n; i++) pr[i] = param_type(cc, &d->params[i]);
    tc_sem *ret = infer_fn_ret(cc, d);
    tc_sem *sig = tc_lower_function_scoped(cc->sem, cc->scope, d->params, pr, n, d->ret, ret, d->is_cfn);
    if (pr != local_pr) free(pr);
    cc->scope = saved;
    leave_decl_src(cc, psrc);
    return sig;
}

/* Bind the type of module-level `let const` `v` on its symbol `y`: the annotation, else the
 * initializer's type (checked against the annotation when both exist). Called by the module pass
 * in declaration order AND on demand — a function whose return type is INFERRED has its body
 * typed while fn signatures are recorded, before this pass reaches the globals; a global read
 * there was `any`, the expression sems memoized that way, and `GREETING + SEP` lowered as an
 * integer ADD over two string pointers (layered module_string_const). Re-entrant reads during
 * the initializer's own typing see `any` (the in-progress marker), never recurse. */
/* Type a module-level `let` — its annotation and its initializer — AT MODULE LEVEL: in the module
 * scope, as its own file sees names, outside any function context (a shadowing parameter of whoever
 * first read the global must not poison it). ONE path for the pre-pass and for on-demand reads
 * (an inferred-return fn's body may read a global before the pre-pass reaches it), for the plain
 * symbol and for an `import X as Y` alias (both carry `sym->var`). Memoized on `y->type`. */
tc_sem *global_type(tc_check *cc, const tc_vardecl *v, tc_sem *t) { return v->is_const ? tc_sem_const(cc->sem, t) : t; }

void bind_global_var(tc_check *cc, tc_scope *g, tc_sym *y, tc_vardecl *el) {
    if (y->type) return;
    tc_vardecl *v = el->dsource ? el->dsource : el;           /* an element types through its declaration */
    if (y->binding) {                                         /* re-entered through its own initializer: check_global_reads reports it */
        if (v->type && !v->dkind) y->type = global_type(cc, v, tc_lower_type_scoped(cc->sem, g, v->type));
        else { y->type = P(cc, TCS_ERROR); cc->global_cycles++; }
        return;
    }
    y->binding = 1;
    const void *sav_unit = tl_body_unit; tl_body_unit = NULL;
    const char *psrc = enter_decl_src(cc, y->decl);           /* its initializer resolves names as ITS file sees them */
    tc_scope *sc_scope = cc->scope; void *sc_this = cc->this_type; int sc_static = cc->in_static;
    void *sc_decl = cc->cur_decl, *sc_meth = cc->cur_method, *sc_yl = cc->yield_lub, *sc_yl_e = cc->yield_empty;
    int sc_collecting = cc->collecting; void *sc_collected = cc->collected, *sc_clit = cc->collected_lit, *sc_clit_e = cc->collected_empty;
    cc->scope = g; cc->this_type = NULL; cc->in_static = 0; cc->cur_decl = NULL; cc->cur_method = NULL; cc->yield_lub = NULL;
    cc->collecting = 0; cc->collected = NULL; cc->collected_empty = NULL; cc->yield_empty = NULL;
    if (v->dkind == '(' && v->type)
        diag_at(cc, v->type->line, v->type->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple destructuring takes no annotation");
    tc_sem *vt = v->type && v->dkind != '(' ? global_type(cc, v, tc_lower_type_scoped(cc->sem, g, v->type)) : NULL;
    if (vt && vt->kind == TCS_FUNCTION && v->init && v->init->kind == TC_E_LAMBDA) cc->lam_expected = vt;
    fn_value_context(cc, v->init, vt);
    tc_sem *it = v->init ? type_of(cc, v->init) : NULL;
    if (it && void_not_a_value(cc, v->init, it, "a global cannot hold it")) it = P(cc, TCS_ERROR);
    if (it && it->kind == TCS_TUPLE && !v->dkind && v->init->kind != TC_E_YIELD && v->init->kind != TC_E_TUPLE &&
        !(v->init->kind == TC_E_CHANNEL && v->init->mode == 2)) {
        diag(cc, v->init, tuple_value_rule(v->init), "a tuple must be destructured ('let const (a, b) = ...'), not bound to one global");
        it = P(cc, TCS_ERROR);
    }
    if (vt && vt->kind == TCS_TUPLE) vt = P(cc, TCS_ERROR);
    if (!v->type && untyped_empty_use(cc, v->init)) it = P(cc, TCS_ERROR);   /* spec 3.4.4: no `never[]` */
    if (vt && it && !assignable_ctx(cc, v->init, it, vt)) {
        diag_general(cc, v->init->line, v->init->col, fit_code(cc, v->init, it, vt, TC_RULE_TYPE_MISMATCH),
                     "initializer does not satisfy the declared type");
        diag_explain(cc, it, vt);
    }
    if (v->dkind) {
        if (!v->dtyped) {
            tc_sem **types = tc_arena_alloc(cc->scratch, sizeof *types * (size_t)(v->ndelems + 1));
            pattern_elem_types(cc, y->decl->line, y->decl->col, v, it ? it : vt, types);
            for (int k = 0; k < v->ndelems; k++) v->dvars[k].dsem = types[k];
            v->dtyped = 1;
        }
        if (!y->type) y->type = el->dsem;
    } else if (!y->type) {                                    /* (a cycle may have set the error) */
        y->type = vt ? vt : global_type(cc, v, it ? it : P(cc, TCS_ANY));
    }
    cc->scope = sc_scope; cc->this_type = sc_this; cc->in_static = sc_static; cc->cur_decl = sc_decl; cc->cur_method = sc_meth;
    cc->yield_lub = sc_yl; cc->yield_empty = sc_yl_e; cc->collecting = sc_collecting; cc->collected = sc_collected; cc->collected_lit = sc_clit; cc->collected_empty = sc_clit_e;
    leave_decl_src(cc, psrc);
    tl_body_unit = sav_unit;
    y->binding = 0;
}

/* Does the AST type `t` reference a type named `nm`? (used for TCE33009: static method using a
 * class template parameter). */
static int type_refs_name(tc_type *t, const char *nm, int nl, int depth) {
    if (!t || depth > 32) return 0;
    if (t->kind == TC_T_NAME && t->namelen == nl && memcmp(t->name, nm, (size_t)nl) == 0) return 1;
    if (type_refs_name(t->of, nm, nl, depth + 1) || type_refs_name(t->ret, nm, nl, depth + 1)) return 1;
    for (int i = 0; i < t->nlist; i++)  if (type_refs_name(t->list[i], nm, nl, depth + 1))  return 1;
    for (int i = 0; i < t->ngargs; i++) if (type_refs_name(t->gargs[i], nm, nl, depth + 1)) return 1;
    return 0;
}

/* Type names that resolve without a scope symbol: primitives + builtin runtime types. */
static int is_builtin_type_name(const char *n, int len) {
    static const char *names[] = { "int", "uint", "byte", "f32", "f64", "bool", "string", "void",
                                   "never", "null", "sender", "receiver", "channel", "process", "inbox",
                                   "Self" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (name_eq(n, len, names[i], (int)strlen(names[i]))) return 1;
    return 0;
}

/* C-style sized-integer spellings get a targeted hint (the reference's /samples use them). */
static int is_sized_int_name(const char *n, int len) {
    static const char *names[] = { "u8", "u16", "u32", "u64", "i8", "i16", "i32", "i64",
                                   "f16", "usize", "isize", "char" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (name_eq(n, len, names[i], (int)strlen(names[i]))) return 1;
    return 0;
}

static int ann_mgen_has(tc_check *cc, const char *nm, int nl) {
    const tc_generic *gs = (const tc_generic *)cc->ann_mgens;
    for (int i = 0; i < cc->ann_nmgens; i++)
        if (name_eq(gs[i].name, gs[i].namelen, nm, nl)) return 1;
    return 0;
}

/* Validate a type annotation's name references: a name resolving to a value (var/param) → TCE03006;
 * generic args on a non-generic type → TCE03005. Recurses through composite type forms. */
/* TCE05018: tuples are returns/unpacking only — never a parameter type. */
/* a tuple type, written out or through a name that stands for one */
static int names_ctor(tc_check *cc, tc_type *t) {
    tc_sem *s = tc_lower_type_scoped(cc->sem, cc->scope, t);
    return s && s->kind == TCS_NOMINAL && s->ctor;
}

int names_tuple(tc_check *cc, tc_type *t) {
    if (!t) return 0;
    if (t->kind == TC_T_TUPLE) return 1;
    if (t->kind != TC_T_NAME) return 0;
    tc_sem *s = tc_lower_type_scoped(cc->sem, cc->scope, t);
    return s && s->kind == TCS_TUPLE;
}

void check_param_type(tc_check *cc, tc_type *t) {
    if (names_tuple(cc, t))
        diag_at(cc, t->line, t->col, TC_RULE_TUPLE_MISPLACED_TYPE,
                "a tuple cannot be a parameter type - pass the values as separate parameters");
}

/* A channel message type is a storable value type (spec 3.1.24): void, never, a tuple, an impl descriptor and an
 * inbox receive end are refused. Returns 0 after reporting TCE30001 at (line, col). */
int check_channel_elem(tc_check *cc, tc_sem *el, uint32_t line, uint32_t col) {
    const char *why = tc_sem_channel_message_error(el);
    if (!why) return 1;
    if (!strcmp(why, "a tuple")) return 0;
    diag_at(cc, line, col, TC_RULE_TYPE_MISMATCH, "a channel message type must be a storable value type, not %s", why);
    return 0;
}

/* Explicit argument annotations are checked separately; only alias-introduced semantic structure
 * is visited here. Nominal declaration bodies are never expanded. */
static const char *channel_alias_error(const tc_sem *type, tc_sem *const *args, int nargs) {
    if (!type) return NULL;
    const tc_sem *local[32], **seen = local;
    size_t count = 1, capacity = 32;
    seen[0] = type;
    const char *why = NULL;
    for (size_t next = 0; next < count && !why; next++) {
        const tc_sem *node = seen[next];
        int supplied = 0;
        for (int i = 0; i < nargs; i++) if (node == args[i]) { supplied = 1; break; }
        if (supplied) continue;
        if (node->kind == TCS_NOMINAL && node->nmembers == 1 &&
            (node->decl == &tc_b_channel || node->decl == &tc_b_sender ||
             node->decl == &tc_b_receiver || node->decl == &tc_b_inbox)) {
            why = tc_sem_channel_message_error(node->members[0]);
            if (why) break;
        }
        for (int i = -1; i < node->nmembers; i++) {
            const tc_sem *child = i < 0 ? node->elem : node->members[i];
            if (!child) continue;
            size_t j = 0;
            while (j < count && seen[j] != child) j++;
            if (j < count) continue;
            if (count == capacity) {
                if (capacity > SIZE_MAX / (2 * sizeof(*seen))) goto out_of_memory;
                size_t grown_capacity = capacity * 2;
                const tc_sem **grown = malloc(grown_capacity * sizeof(*grown));
                if (!grown) goto out_of_memory;
                memcpy(grown, seen, count * sizeof(*grown));
                if (seen != local) free(seen);
                seen = grown; capacity = grown_capacity;
            }
            seen[count++] = child;
        }
    }
    if (seen != local) free(seen);
    return why;
out_of_memory:
    fprintf(stderr, "typec: out of memory (channel type validation)\n");
    abort();
}

/* A generic type's channels take their message type from its arguments: `H<void>` with `let c: channel<T>`. */
static int check_instance_channels(tc_check *cc, tc_sem *s, uint32_t line, uint32_t col, int depth) {
    if (!s || depth > 6) return 1;
    if (s->kind == TCS_NULLABLE && s->elem && s->elem->kind == TCS_VOID) {
        diag_at(cc, line, col, TC_RULE_TYPE_NULLABLE_VOID, "'void?' is not a type: void has no value to be null");
        return 0;
    }
    if (s->kind == TCS_NULLABLE || s->kind == TCS_ARRAY) return check_instance_channels(cc, s->elem, line, col, depth + 1);
    if (s->kind == TCS_STRUCT) {
        for (int i = 0; i < s->nmembers; i++)
            if (!check_instance_channels(cc, s->members[i], line, col, depth + 1)) return 0;
        return 1;
    }
    if (s->kind != TCS_NOMINAL || !s->nmembers) return 1;
    if (s->decl == &tc_b_channel || s->decl == &tc_b_sender || s->decl == &tc_b_receiver || s->decl == &tc_b_inbox)
        return check_channel_elem(cc, s->members[0], line, col);
    tc_decl *d = (tc_decl *)s->decl;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->ngenerics != s->nmembers) return 1;
    tc_gbind binds[TC_MAX_GENERICS];
    for (int i = 0; i < d->ngenerics; i++) binds[i] = (tc_gbind){d->generics[i].name, d->generics[i].namelen, s->members[i]};
    for (int i = 0; i < d->aliased->nfields; i++) {
        tc_sem *field = tc_subst(cc->sem, lower_decl_type(cc, d, d->aliased->fields[i].type), binds, d->ngenerics);
        if (!check_instance_channels(cc, field, line, col, depth + 1)) return 0;
    }
    for (int i = 0; i < d->aliased->nattrs; i++) {
        tc_attr *a = &d->aliased->attrs[i];
        if ((!a->type && !a->init) || a->is_static) continue;
        tc_sem *field = tc_subst(cc->sem, attr_type(cc, d, a), binds, d->ngenerics);
        if (!check_instance_channels(cc, field, line, col, depth + 1)) return 0;
    }
    return 1;
}

/* A variant has a constructor; each constructor's payload names are unique and carry no default. */
static void check_variant_shape(tc_check *cc, tc_type *t) {
    if (t->nctors == 0) diag_at(cc, t->line, t->col, TC_RULE_VARIANT_EMPTY, "a variant declares at least one constructor");
    for (int i = 0; i < t->nctors; i++) {
        tc_vctor *c = &t->ctors[i];
        if (c->default_at) diag(cc, c->default_at, TC_RULE_VARIANT_DUPLICATE_FIELD, "constructor '%.*s': a payload has no default value", c->namelen, c->name);
        for (int a = 0; a < c->nparams; a++)
            for (int b = 0; b < a; b++)
                if (name_eq(c->params[a].name, c->params[a].namelen, c->params[b].name, c->params[b].namelen)) {
                    diag_at(cc, t->line, t->col, TC_RULE_VARIANT_DUPLICATE_FIELD, "constructor '%.*s' repeats the payload name '%.*s'",
                            c->namelen, c->name, c->params[a].namelen, c->params[a].name);
                    b = a;
                }
    }
}

/* An interface holds instance-method headers: no fields, no static members, interface supertypes only. */
static void check_interface_shape(tc_check *cc, tc_type *t) {
    for (int i = 0; i < t->nsupers; i++) {
        tc_sem *sm = tc_lower_type_scoped(cc->sem, cc->scope, t->supers[i]);
        const tc_decl *sd = sm->kind == TCS_NOMINAL ? (const tc_decl *)sm->decl : NULL;
        if (sm->kind != TCS_ERROR && !(sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_INTERFACE))
            diag_at(cc, t->line, t->col, TC_RULE_INTERFACE_INVALID_SUPERTYPE, "interface supertype must be an interface");
    }
    for (int i = 0; i < t->nattrs; i++)
        diag_at(cc, t->attrs[i].line, t->attrs[i].col, TC_RULE_FUNCTION_INTERFACE_DEFAULT, "field '%.*s': an interface declares method headers only", t->attrs[i].namelen, t->attrs[i].name);
    for (int i = 0; i < t->nmethods; i++)
        if (t->methods[i].is_static)
            diag_at(cc, t->methods[i].line, t->methods[i].col, TC_RULE_FUNCTION_INTERFACE_DEFAULT, "static method '%.*s': interface methods are instance methods", t->methods[i].namelen, t->methods[i].name);
    if (t->n_static_blocks) diag_at(cc, t->line, t->col, TC_RULE_FUNCTION_INTERFACE_DEFAULT, "an interface declares method headers only");
}

static void operator_header(tc_check *cc, tc_decl *d, tc_method *wm, tc_scope *g);

/* An inline interface or variant type answers to the rules of a named declaration. */
static void check_inline_body(tc_check *cc, tc_type *t) {
    if (t->kind == TC_T_VARIANT) check_variant_shape(cc, t);
    if (t->kind == TC_T_INTERFACE && cc->scope) {
        tc_sem *s = tc_lower_type_scoped(cc->sem, cc->scope, t);
        tc_decl *d = s && s->kind == TCS_NOMINAL ? (tc_decl *)s->decl : NULL;
        if (d) for (int i = 0; i < t->nmethods; i++) operator_header(cc, d, &t->methods[i], cc->scope);
    }
    for (int i = 0; i < t->nctors; i++)
        for (int j = 0; j < i; j++)
            if (name_eq(t->ctors[j].name, t->ctors[j].namelen, t->ctors[i].name, t->ctors[i].namelen))
                { diag_at(cc, t->line, t->col, TC_RULE_VARIANT_DUPLICATE_CONSTRUCTOR, "duplicate variant constructor '%.*s'", t->ctors[i].namelen, t->ctors[i].name); break; }
    for (int i = 0; i < t->nmethods; i++) {
        tc_method *me = &t->methods[i];
        if (me->namelen == 4 && memcmp(me->name, "init", 4) == 0)
            diag_at(cc, me->line, me->col, TC_RULE_TCE130, "interface method cannot be named 'init'");
        if (me->body_expr || me->body_block)
            diag_at(cc, me->line, me->col, TC_RULE_FUNCTION_INTERFACE_DEFAULT, "interface method '%.*s' has a body: an interface declares headers only", me->namelen, me->name);
        if (me->is_cfn)
            diag_at(cc, me->line, me->col, TC_RULE_CLASS_COROUTINE_METHOD, "method '%.*s' is declared with 'cfn': a method is declared with 'fn', coroutine methods are not supported", me->namelen, me->name);
        if (me->ngenerics)
            diag_at(cc, me->line, me->col, TC_RULE_TCE065, "interface method '%.*s' cannot be generic (no single body to dispatch through the interface)", me->namelen, me->name);
        for (int p = 0; p < me->nparams; p++)
            if (me->params[p].def) { diag_at(cc, me->line, me->col, TC_RULE_FUNCTION_INTERFACE_DEFAULT, "an interface method cannot declare a default parameter value"); break; }
        for (int p = 0; p < me->nparams; p++)
            if (!me->params[p].type && !me->params[p].def)
                diag_at(cc, me->line, me->col, TC_RULE_FUNCTION_UNTYPED_PARAMETER, "parameter '%.*s' has no type: write one",
                        me->params[p].namelen, me->params[p].name ? me->params[p].name : "");
        for (int j = 0; j < i; j++)
            if (name_eq(t->methods[j].name, t->methods[j].namelen, me->name, me->namelen) && methods_same_sig(cc, cc->scope, &t->methods[j], me))
                { diag_at(cc, me->line, me->col, TC_RULE_TCE062, "duplicate method '%.*s'", me->namelen, me->name); break; }
    }
    if (t->kind == TC_T_INTERFACE) check_interface_shape(cc, t);
}

/* The checks a written `const` must pass: only on a reference type, and only once. */
static void check_const_type(tc_check *cc, tc_type *t) {
    tc_sem *inner = tc_lower_type_scoped(cc->sem, cc->scope, t->of);
    if (!inner || inner->kind == TCS_ERROR || cc->concrete_instance) return;
    if (sem_readonly(inner))
        diag_at(cc, t->line, t->col, TC_RULE_TYPE_REDUNDANT_CONST, "'const' is applied to a type that is already const");
    else if (tc_sem_const(cc->sem, inner) == inner && inner->kind != TCS_TUPLE)
        diag_at(cc, t->line, t->col, TC_RULE_TYPE_CONST_BASIC, "'const' on a type whose values are copied: it has no read-only form");
}

/* Spec 2.5.6: a guard names a parameter and claims a type that parameter can hold. */
void check_guard_result(tc_check *cc, const tc_param *params, int n, const tc_type *ret) {
    if (!ret || ret->kind != TC_T_GUARD) return;
    const tc_param *param = NULL;
    for (int i = 0; i < n && params; i++)
        if (params[i].name && name_eq(params[i].name, params[i].namelen, ret->name, ret->namelen)) param = &params[i];
    if (!param) {
        diag_at(cc, ret->line, ret->col, TC_RULE_FUNCTION_GUARD_UNKNOWN_PARAMETER, "'%.*s' is not a parameter of this function", ret->namelen, ret->name);
        return;
    }
    if (!param->type || !ret->of) return;
    tc_sem *held = tc_lower_type_scoped(cc->sem, cc->scope, param->type);
    tc_sem *claim = tc_lower_type_scoped(cc->sem, cc->scope, ret->of);
    if (held->kind == TCS_ERROR || claim->kind == TCS_ERROR || tc_sem_contains_named(held) || tc_sem_contains_named(claim)) return;
    if (held->kind == TCS_NULLABLE) {
        held = held->elem;
        if (claim->kind == TCS_NULLABLE) claim = claim->elem;
    }
    if (!prove_checked_type_readonly(cc, tc_sem_unqual(cc->sem, claim), tc_sem_unqual(cc->sem, held), TC_REL_CONVERSION_FREE))
        diag_at(cc, ret->line, ret->col, TC_RULE_FUNCTION_GUARD_NOT_NARROWING, "a guard claims a type its parameter '%.*s' cannot hold", ret->namelen, ret->name);
}

static void check_struct_join(tc_check *cc, tc_type *t);
static void check_combined_reqs(tc_check *cc, tc_sem *t, tc_decl *self, uint32_t line, uint32_t col);

/* a join operand: a generic struct instance stands for its fields */
static tc_sem *join_member_sem(tc_check *cc, tc_type *t) {
    tc_sem *m = tc_lower_type_scoped(cc->sem, cc->scope, t);
    tc_sem *fields = tc_lower_struct_instance(cc->sem, m);
    return fields ? fields : m;
}

static tc_decl *nominal_type_decl(tc_sem *t) {
    if (!t || t->kind != TCS_NOMINAL || !t->decl || sem_is_builtin_decl(t->decl)) return NULL;
    tc_decl *d = (tc_decl *)t->decl;
    return d->kind == TC_D_TYPE ? d : NULL;
}

/* Spec 3.1.13: the type written after `as` resolves as any type name does and is int, uint or byte,
 * an alias included. The first visit settles the enum's encoding; cc->scope is the enum's scope. */
static void resolve_enum_backing(tc_check *cc, tc_type *t) {
    if (!t->enum_as) return;
    if (!t->enum_as_state) {
        int before = cc->errors;
        check_type_ann(cc, t->enum_as);
        tc_sem *b = tc_lower_type_scoped(cc->sem, cc->scope, t->enum_as);
        tc_token_kind enc = b->kind == TCS_INT ? TC_KW_INT : b->kind == TCS_UINT ? TC_KW_UINT : b->kind == TCS_BYTE ? TC_KW_BYTE : 0;
        if (cc->errors != before || b->kind == TCS_ERROR) { t->enc = 0; t->enum_as_state = 2; }
        else if (!enc || t->enum_as->kind != TC_T_NAME) { t->enc = 0; t->enum_as_state = 3; }
        else { t->enc = enc; t->enum_as_state = 1; }
    }
    if (t->enum_as_state == 3)
        diag_at(cc, t->enum_as->line, t->enum_as->col, TC_RULE_ENUM_INVALID_BACKING_TYPE,
                "an enum's backing type is 'int', 'uint' or 'byte', or an alias of one of them");
}

/* Spec 3.1.13: case names are unique, values strictly increase, and every value fits the backing
 * type, declared or the smallest of byte, uint and int that holds them all. */
static void check_enum_decl(tc_check *cc, tc_type *t) {
    enum { CAP = 256 };
    resolve_enum_backing(cc, t);
    if (t->necases > CAP) return;
    tc_enum_value values[CAP];
    tc_enum_values(t, values);
    for (int i = 0; i < t->necases; i++)
        for (int j = 0; j < i; j++)
            if (name_eq(t->ecases[j].name, t->ecases[j].namelen, t->ecases[i].name, t->ecases[i].namelen))
                { diag_at(cc, t->ecases[i].line, t->ecases[i].col, TC_RULE_ENUM_DUPLICATE_CASE, "enum repeats the case '%.*s'", t->ecases[i].namelen, t->ecases[i].name); break; }
    int negative = 0, above_byte = 0;
    for (int i = 0; i < t->necases; i++) {
        if (i && t->ecases[i].value && !values[i].overflow && tc_enum_value_compare(values[i], values[i - 1]) <= 0)
            diag_at(cc, t->ecases[i].line, t->ecases[i].col, TC_RULE_ENUM_DECREASING_VALUE, "case '%.*s' is not above the case before it: enum values strictly increase",
                    t->ecases[i].namelen, t->ecases[i].name);
        negative |= values[i].negative;
        above_byte |= !values[i].negative && values[i].magnitude > 255;
    }
    tc_token_kind backing = t->enc ? t->enc : negative ? TC_KW_INT : above_byte ? TC_KW_UINT : TC_KW_BYTE;
    for (int i = 0; i < t->necases; i++) {
        tc_enum_value v = values[i];
        int fits = !v.overflow &&
                   (backing == TC_KW_BYTE ? !v.negative && v.magnitude <= 255 :
                    backing == TC_KW_UINT ? !v.negative :
                    v.negative ? v.magnitude <= (uint64_t)INT64_MAX + 1 : v.magnitude <= (uint64_t)INT64_MAX);
        if (!fits)
            diag_at(cc, t->ecases[i].line, t->ecases[i].col, TC_RULE_ENUM_VALUE_OUT_OF_RANGE, "the value of case '%.*s' does not fit the enum's backing type '%s'",
                    t->ecases[i].namelen, t->ecases[i].name, backing == TC_KW_BYTE ? "byte" : backing == TC_KW_UINT ? "uint" : "int");
    }
}

int type_name_not_imported(tc_check *cc, const tc_type *t) {
    if (!t || t->kind != TC_T_NAME || !cc->scope) return 0;
    int seg = t->namelen;
    for (int i = 0; i < t->namelen; i++) if (t->name[i] == '.') { seg = i; break; }
    tc_sym *s = tc_scope_lookup(cc->scope, t->name, seg);
    if (seg == t->namelen && ann_mgen_has(cc, t->name, seg)) return 0;
    if (s && s->kind == TC_SYM_TYPE && seg == t->namelen && !name_visible(cc, s)) {   /* cross-module type used without importing it */
        diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE, "type '%.*s' is defined in another module and not imported here", seg, t->name);
        return 1;
    }
    if (s && (s->kind == TC_SYM_NAMESPACE || s->kind == TC_SYM_TYPE) && seg != t->namelen && !name_visible(cc, s)) {
        diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE, "'%.*s' is defined in another module and not imported here", seg, t->name);
        return 1;
    }
    return 0;
}

/* Spec 2.1.5: every type name written in `t` is one this file declares or imports. */
void check_type_reach(tc_check *cc, const tc_type *t) {
    if (!t) return;
    if (t->kind == TC_T_NAME) type_name_not_imported(cc, t);
    check_type_reach(cc, t->of); check_type_reach(cc, t->ret);
    for (int i = 0; i < t->nlist; i++) check_type_reach(cc, t->list[i]);
    for (int i = 0; i < t->ngargs; i++) check_type_reach(cc, t->gargs[i]);
}

/* The written types of a lambda or a nested function pass the checks every annotation does, in cc->scope. */
void check_callable_annotations(tc_check *cc, tc_param *params, int nparams, tc_type *ret) {
    for (int j = 0; j < nparams; j++) { check_param_type(cc, params[j].type); check_type_ann(cc, params[j].type); }
    check_type_ann(cc, ret);
}

typedef struct { tc_method *m; tc_decl *owner; tc_gbind *b; int nb; int adopted; } inst_method;

/* The methods `d` provides, each with its owner and the owner's type arguments: its own, then those of
 * the implementations it adopts. `b` are the type arguments of `d` (none: as declared). */
static void instance_methods(tc_check *cc, tc_decl *d, tc_gbind *b, int nb, int adopted, inst_method *out, int *n, int cap, int depth) {
    tc_type *body = d->aliased;
    for (int i = 0; i < body->nmethods && *n < cap; i++) {
        inst_method *im = &out[(*n)++];
        im->m = &body->methods[i]; im->owner = d; im->b = b; im->nb = nb; im->adopted = adopted;
    }
    if (body->kind == TC_T_INTERFACE || depth > 8) return;
    for (int i = 0; i < body->nsupers; i++) {
        tc_sem *st = body->supers[i] ? lower_decl_type(cc, d, body->supers[i]) : NULL;
        if (st && nb > 0) st = tc_subst(cc->sem, st, b, nb);
        tc_decl *sd = st && st->kind == TCS_NOMINAL ? (tc_decl *)st->decl : NULL;
        if (!sd || sd->kind != TC_D_TYPE || !sd->aliased || sd->aliased->kind != TC_T_IMPL) continue;
        tc_gbind *sb = sd->ngenerics > 0 ? tc_arena_alloc(cc->scratch, sizeof(tc_gbind) * TC_MAX_GENERICS) : NULL;
        instance_methods(cc, sd, sb, sb ? nominal_arg_binds(st, sb) : 0, 1, out, n, cap, depth + 1);
    }
}

/* Spec 3.9 step 1: the type arguments of an instance may not make two methods of one name take the same
 * parameter types: its own methods, and for a class those of the implementations it adopts. The interfaces
 * a class instance lists are instances too. Reported at (line, col), where the instance is written. */
static void instance_overloads_at(tc_check *cc, tc_sem *inst, uint32_t line, uint32_t col, int depth) {
    if (inst && inst->kind == TCS_NULLABLE) inst = inst->elem;
    tc_decl *d = inst && inst->kind == TCS_NOMINAL ? (tc_decl *)inst->decl : NULL;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->ngenerics <= 0 || depth > 8) return;
    int k = d->aliased->kind;
    if (k != TC_T_CLASS && k != TC_T_INTERFACE && k != TC_T_IMPL) return;
    tc_gbind b[TC_MAX_GENERICS]; int nb = nominal_arg_binds(inst, b);
    if (nb <= 0) return;
    for (int g = 0; g < nb; g++) if (!b[g].type || tc_sem_contains_named(b[g].type)) return;   /* generic code: reported where the instance is made */
    enum { CAP = 256 };
    inst_method as_declared[CAP], bound[CAP];
    int nd = 0, n = 0;
    instance_methods(cc, d, NULL, 0, 0, as_declared, &nd, CAP, 0);
    instance_methods(cc, d, b, nb, 0, bound, &n, CAP, 0);
    for (int x = 1; x < n && nd == n; x++)
        for (int y = 0; y < x; y++) {
            inst_method *mx = &bound[x], *my = &bound[y], *dx = &as_declared[x], *dy = &as_declared[y];
            if (mx->m->ngenerics > 0 || my->m->ngenerics > 0 || !tc_method_names_overlap(mx->m, my->m) || mx->m->nparams != my->m->nparams) continue;
            if (name_eq(mx->m->name, mx->m->namelen, "init", 4) && (mx->adopted || my->adopted)) continue;
            if ((mx->adopted && !my->adopted && my->m->is_override) || (my->adopted && !mx->adopted && mx->m->is_override)) continue;
            if (methods_same_sig_at(cc, dx->m, dx->owner, dx->b, dx->nb, dy->m, dy->owner, dy->b, dy->nb)) continue;   /* a duplicate of the declaration itself, reported there */
            if (!methods_same_sig_at(cc, mx->m, mx->owner, mx->b, mx->nb, my->m, my->owner, my->b, my->nb)) continue;
            int overridden = 0;                       /* two adopted methods the class replaces with one override */
            for (int o = 0; mx->adopted && my->adopted && !overridden && o < n; o++)
                overridden = !bound[o].adopted && bound[o].m->is_override &&
                             methods_same_sig_at(cc, bound[o].m, bound[o].owner, bound[o].b, bound[o].nb, mx->m, mx->owner, mx->b, mx->nb);
            if (overridden) continue;
            char tb[160]; tc_sem_to_string(inst, tb, sizeof tb);
            diag_at(cc, line, col, TC_RULE_FUNCTION_DUPLICATE_OVERLOAD, "'%s' has two '%.*s' methods with the same parameter types", tb, mx->m->namelen, mx->m->name);
            return;
        }
    if (k != TC_T_CLASS) return;
    for (int i = 0; i < d->aliased->nsupers - d->aliased->n_impl_supers; i++) {
        tc_sem *st = d->aliased->supers[i] ? lower_decl_type(cc, d, d->aliased->supers[i]) : NULL;
        if (st) instance_overloads_at(cc, tc_subst(cc->sem, st, b, nb), line, col, depth + 1);
    }
}

void check_instance_overloads(tc_check *cc, tc_sem *inst, uint32_t line, uint32_t col) {
    instance_overloads_at(cc, inst, line, col, 0);
}

/* The instances a written type names, each checked as check_instance_overloads does, in cc->scope. */
void check_instance_types(tc_check *cc, tc_type *t) {
    if (!t) return;
    if (t->kind == TC_T_NAME && t->ngargs > 0) check_instance_overloads(cc, tc_lower_type_scoped(cc->sem, cc->scope, t), t->line, t->col);
    if (t->kind == TC_T_NULLABLE || (t->kind == TC_T_NAME && t->ngargs > 0))
        check_instance_channels(cc, tc_lower_type_scoped(cc->sem, cc->scope, t), t->line, t->col, 0);
    check_instance_types(cc, t->of); check_instance_types(cc, t->ret);
    for (int i = 0; i < t->nlist; i++) check_instance_types(cc, t->list[i]);
    for (int i = 0; i < t->ngargs; i++) check_instance_types(cc, t->gargs[i]);
    for (int i = 0; i < t->nfields; i++) check_instance_types(cc, t->fields[i].type);
}

void check_type_ann(tc_check *cc, tc_type *t) {
    if (!t) return;
    if (t->returns_new) {
        tc_sem *r = tc_sem_unqual(cc->sem, tc_lower_type_scoped(cc->sem, cc->scope, t));
        if (r && r->kind != TCS_ERROR && r->kind != TCS_ANY &&
            (r->kind == TCS_NULLABLE || r->kind == TCS_TUPLE || tc_sem_const(cc->sem, r) == r))
            diag_at(cc, t->line, t->col, TC_RULE_MUTABILITY_FRESH, "'new' requires a non-nullable reference result");
    }
    if (t->kind == TC_T_NAME && t->ngargs > 0) check_instance_overloads(cc, tc_lower_type_scoped(cc->sem, cc->scope, t), t->line, t->col);
    if (t->kind == TC_T_ENUM) check_enum_decl(cc, t);
    if (t->kind == TC_T_TUPLE)
        for (int i = 0; i < t->nlist; i++)
            if (names_tuple(cc, t->list[i]))
                diag_at(cc, t->list[i]->line, t->list[i]->col, TC_RULE_TUPLE_NESTED, "a tuple's elements are never tuples");
    if (names_tuple(cc, t->of))
        diag_at(cc, t->of->line, t->of->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not a nullable, an array element or a const type");
    for (int i = 0; i < t->ngargs; i++)
        if (names_tuple(cc, t->gargs[i]))
            diag_at(cc, t->gargs[i]->line, t->gargs[i]->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not a type argument");
    if (t->kind == TC_T_FN)
        for (int i = 0; i < t->nlist; i++)
            if (names_tuple(cc, t->list[i]))
                diag_at(cc, t->list[i]->line, t->list[i]->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not a parameter type");
    if (t->kind == TC_T_FN) check_guard_result(cc, t->fn_params, t->nlist, t->ret);
    if (t->kind == TC_T_FN && t->fn_params) check_dup_params(cc, t->fn_params, t->nlist, t->line, t->col);
    if (t->kind == TC_T_FN && t->rest_bad)
        diag_at(cc, t->line, t->col, TC_RULE_FUNCTION_REST_CONTEXT, "a function type has a fixed parameter list: no rest group");
    if ((t->kind == TC_T_INTERFACE || t->kind == TC_T_VARIANT) && t != cc->ann_root) check_inline_body(cc, t);
    if (t->kind == TC_T_CLASS && t != cc->ann_root)
        diag_at(cc, t->line, t->col, TC_RULE_CLASS_ANONYMOUS, "a class is declared only as the whole body of a named type: write 'type Name = class { ... }' and use the name here");
    if (t->kind == TC_T_CONST && t->of && cc->scope) check_const_type(cc, t);
    if (t->kind == TC_T_FN && t->ret_const)
        diag_at(cc, t->line, t->col, TC_RULE_FUNCTION_INCOMPLETE_RESULT_TYPE, "'-> const' needs a body to infer from: write the result type");
    if (t->kind == TC_T_UNION &&                         /* unions are generic-constraint-only; `int | null` = `int?` */
        !(cc->scope && tc_is_strenum_decl(nominal_type_decl(tc_lower_type_scoped(cc->sem, cc->scope, t))))) {
        if (cc->ann_root == t) {                         /* spec 3.1.26: the declaration is the error, once */
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_ARBITRARY_UNION, "a union of alternatives cannot be given a name: write the bound out where it is used");
            return;
        }
        diag_at(cc, t->line, t->col, TC_RULE_TYPE_ARBITRARY_UNION, "union types are only valid as generic constraints (use 'T?' for nullability)");
    }
    if (t->kind == TC_T_NULLABLE && t->of && cc->scope) {   /* `T??` as written or through an alias; `void?` */
        tc_sem *inner = tc_lower_type_scoped(cc->sem, cc->scope, t->of);
        if (inner && inner->kind == TCS_NULLABLE && !cc->concrete_instance)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_REDUNDANT_NULLABLE, "doubly-nullable type (nullable of a nullable)");
        else if (inner && inner->kind == TCS_VOID)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_NULLABLE_VOID, "'void?' is not a type: void has no value to be null");
    }
    if (t->kind == TC_T_NAME && cc->scope && t->ngargs == 1 && t->gargs[0] &&
        (name_eq(t->name, t->namelen, "channel", 7) || name_eq(t->name, t->namelen, "sender", 6) ||
         name_eq(t->name, t->namelen, "receiver", 8) || name_eq(t->name, t->namelen, "inbox", 5)))
        check_channel_elem(cc, tc_lower_type_scoped(cc->sem, cc->scope, t->gargs[0]), t->gargs[0]->line, t->gargs[0]->col);
    if (t->kind == TC_T_NAME && cc->scope) {
        int seg = t->namelen;
        for (int i = 0; i < t->namelen; i++) if (t->name[i] == '.') { seg = i; break; }
        tc_sym *s = tc_scope_lookup(cc->scope, t->name, seg);
        tc_sem *ann_sem = NULL;
        tc_decl *pd = NULL;                                  /* a type named by a namespace path, the whole name */
        int ns_missing = 0;
        if (s && s->kind == TC_SYM_NAMESPACE && s->decl && s->decl->kind == TC_D_NAMESPACE && seg != t->namelen) {
            tc_decl *at = s->decl; int pos = seg + 1;
            while (at && at->kind == TC_D_NAMESPACE && pos < t->namelen) {
                int e = pos; while (e < t->namelen && t->name[e] != '.') e++;
                tc_decl *child = tc_namespace_child(at, t->name + pos, e - pos, NULL);
                if (!child) ns_missing = 1;
                if (child && tc_ns_member_hidden(at, child, NULL)) child = NULL;
                at = child; pos = e + 1;
                if (at && at->kind == TC_D_TYPE) { pd = e == t->namelen ? at : NULL; break; }
            }
            if (at && at->kind != TC_D_TYPE) ns_missing = 2;
            if (at && !pd && !names_ctor(cc, t)) ns_missing = 2;
        } else if (s && s->kind == TC_SYM_TYPE && seg != t->namelen && !names_ctor(cc, t)) ns_missing = 2;
        int direct_struct = seg == t->namelen && s && s->kind == TC_SYM_TYPE && s->decl &&
            s->decl->kind == TC_D_TYPE && s->decl->ngenerics == 0 && s->decl->aliased &&
            s->decl->aliased->kind == TC_T_STRUCT;
        /* Nongeneric struct fields are checked at their declaration; named aliases still need
         * their introduced structure checked here. Reuse lowering for the bounds check below. */
        if (!direct_struct && ((s && s->kind == TC_SYM_TYPE) || seg != t->namelen) && t->ngargs <= TC_MAX_GENERICS) {
            tc_sem *args[TC_MAX_GENERICS];
            for (int i = 0; i < t->ngargs; i++) args[i] = tc_lower_type_scoped(cc->sem, cc->scope, t->gargs[i]);
            ann_sem = tc_lower_type_scoped(cc->sem, cc->scope, t);
            const char *why = channel_alias_error(ann_sem, args, t->ngargs);
            if (why && strcmp(why, "a tuple")) diag_at(cc, t->line, t->col, TC_RULE_TYPE_MISMATCH, "a channel message type must be a storable value type, not %s", why);
        }
        if (s && (s->kind == TC_SYM_VAR || s->kind == TC_SYM_PARAM))
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE, "type annotation must reference a type, not a variable");
        else if (s && s->kind == TC_SYM_FN)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE, "'%.*s' is a function, not a type", seg, t->name);
        else if (s && s->kind == TC_SYM_NAMESPACE && seg == t->namelen)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE, "'%.*s' is a %s, not a type", seg, t->name,
                    s->decl && s->decl->kind == TC_D_EXTERN ? "extern declaration" : "namespace");
        else if (s && s->kind == TC_SYM_TYPE && s->decl && s->decl->kind == TC_D_TYPE && s->decl->aliased &&
                 s->decl->aliased->kind == TC_T_IMPL && !(seg == 4 && memcmp(t->name, "Self", 4) == 0))   /* an impl is a descriptor, not a value type (spec 3.1.18.4) */
            diag_at(cc, t->line, t->col, TC_RULE_IMPL_NOT_A_TYPE, "'%.*s' is an implementation, not a type: a value has the adopting class's type", seg, t->name);
        else if (type_name_not_imported(cc, t)) { }
        else if (ns_missing)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE, ns_missing == 1 ? "unknown type '%.*s'" : "'%.*s' is not a type", t->namelen, t->name);
        else if (pd && pd->ngenerics == 0 && t->ngargs > 0)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_GENERIC, "type '%.*s' does not accept generic arguments", t->namelen, t->name);
        else if (pd && pd->ngenerics > 0 && t->ngargs != pd->ngenerics)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_ARGUMENT_COUNT, "type '%.*s' expects %d generic argument(s), got %d", t->namelen, t->name, pd->ngenerics, t->ngargs);
        else if (pd && pd->ngenerics > 0 && !type_args_satisfy_bounds(cc, ann_sem ? ann_sem : tc_lower_type_scoped(cc->sem, cc->scope, t)))
            diag_at(cc, t->line, t->col, TC_RULE_GENERIC_BOUND_NOT_SATISFIED, "type argument does not satisfy constraint");
        else if (pd && pd->ngenerics > 0) {
            tc_sem *inst = ann_sem ? ann_sem : tc_lower_type_scoped(cc->sem, cc->scope, t);
            check_instance_channels(cc, inst, t->line, t->col, 0);
            check_type_opcons(cc, inst, t->line, t->col);
        }
        else if (s && s->kind == TC_SYM_TYPE && s->decl && s->decl->ngenerics == 0 && t->ngargs > 0)
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_GENERIC, "type '%.*s' does not accept generic arguments", seg, t->name);
        /* A generic type's NAME is not a type hint on its own: supply every argument or do not use
         * the name here. `t->ngargs == 0` used to be
         * exempt, which let `let b: Box` create a binding whose every member has an UNBOUND `T` —
         * assignable in both directions, so reading `b.v` as a string segfaulted. Forbidding the
         * annotation closes that at the source rather than patching each member consumer.
         * `Self` is exempt: it is a keyword resolved from the enclosing declaration (self_nominal
         * supplies the arguments), and `fn f() -> Self` inside a generic class must keep working. */
        else if (s && s->kind == TC_SYM_TYPE && s->decl && s->decl->ngenerics > 0 &&
                 t->ngargs != s->decl->ngenerics && !(seg == 4 && memcmp(t->name, "Self", 4) == 0))
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_ARGUMENT_COUNT, "type '%.*s' expects %d generic argument(s), got %d", seg, t->name, s->decl->ngenerics, t->ngargs);
        else if (s && s->kind == TC_SYM_TYPE && s->decl && s->decl->ngenerics > 0 && t->ngargs > 0 &&
                 !type_args_satisfy_bounds(cc, ann_sem ? ann_sem : tc_lower_type_scoped(cc->sem, cc->scope, t)))
            diag_at(cc, t->line, t->col, TC_RULE_GENERIC_BOUND_NOT_SATISFIED, "type argument does not satisfy constraint");
        else if (s && s->kind == TC_SYM_TYPE && s->decl && s->decl->ngenerics > 0 && t->ngargs > 0) {
            tc_sem *inst = ann_sem ? ann_sem : tc_lower_type_scoped(cc->sem, cc->scope, t);
            check_instance_channels(cc, inst, t->line, t->col, 0);
            check_type_opcons(cc, inst, t->line, t->col);
        }
        else if (!s && seg == t->namelen && !is_builtin_type_name(t->name, seg) && !ann_mgen_has(cc, t->name, seg)) {
            if (is_sized_int_name(t->name, seg))
                diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE,
                        "unknown type '%.*s' - Type-C integers are only 'int', 'uint' and 'byte'", seg, t->name);
            else
                diag_at(cc, t->line, t->col, TC_RULE_TYPE_NOT_A_TYPE, "unknown type '%.*s'", seg, t->name);
        }
    }
    if (t->kind == TC_T_JOIN) {                             /* `A & B` join validity */
        int has_struct = 0, has_iface = 0;
        for (int i = 0; i < t->nlist; i++) {
            tc_sem *m = join_member_sem(cc, t->list[i]);
            if (tc_sem_is_const(m))
                diag_at(cc, t->line, t->col, TC_RULE_TYPE_BAD_JOIN, "a const type is not a join operand");
            else if (m->kind == TCS_STRUCT) has_struct = 1;
            else if (is_iface_nominal(m)) has_iface = 1;
            else if (m->kind != TCS_NAMED && m->kind != TCS_ANY && m->kind != TCS_ERROR)
                diag_at(cc, t->line, t->col, TC_RULE_TYPE_BAD_JOIN, "invalid join member: only structs and interfaces can be combined with '&'");
        }
        if (has_struct && has_iface)                        /* TCE31004: same-kind rule */
            diag_at(cc, t->line, t->col, TC_RULE_TYPE_BAD_JOIN, "cannot mix a struct and an interface in a '&' join");
        if (has_struct && !has_iface) check_struct_join(cc, t);
        if (has_iface && !has_struct) check_combined_reqs(cc, tc_lower_type_scoped(cc->sem, cc->scope, t), NULL, t->line, t->col);
    }
    if (t->kind == TC_T_STRUCT) {                            /* TCE31006: duplicate field name in a struct type */
        if (t->nfields > TC_MAX_STRUCT_FIELDS) {
            const tc_field *f = &t->fields[TC_MAX_STRUCT_FIELDS];
            diag_at(cc, f->line, f->col, TC_RULE_STRUCT_FIELD_LIMIT, "this struct type declares %d fields: a struct holds at most %d", t->nfields, TC_MAX_STRUCT_FIELDS);
        }
        for (int i = 0; i < t->nfields; i++)
            for (int j = 0; j < i; j++)
                if (name_eq(t->fields[j].name, t->fields[j].namelen, t->fields[i].name, t->fields[i].namelen))
                    { diag_at(cc, t->fields[i].line, t->fields[i].col, TC_RULE_STRUCT_DUPLICATE_FIELD, "duplicate field '%.*s' in struct type", t->fields[i].namelen, t->fields[i].name); break; }
        for (int i = 0; !t->join_operand && i < t->nfields; i++)
            if (t->fields[i].is_override)
                diag_at(cc, t->fields[i].line, t->fields[i].col, TC_RULE_STRUCT_OVERRIDE_UNKNOWN_FIELD, "'@%.*s' overrides a field of the left side of a join: there is no join here",
                        t->fields[i].namelen, t->fields[i].name);
    }
    check_type_ann(cc, t->of); check_type_ann(cc, t->ret);
    for (int i = 0; i < t->nlist; i++)  check_type_ann(cc, t->list[i]);
    for (int i = 0; i < t->ngargs; i++) check_type_ann(cc, t->gargs[i]);
    for (int i = 0; i < t->nsupers; i++) {                  /* a super, an adopted impl or a required interface: a name in reach */
        if (!t->supers[i]) continue;
        type_name_not_imported(cc, t->supers[i]);
        if (t->supers[i]->ngargs > 0)
            check_instance_overloads(cc, tc_lower_type_scoped(cc->sem, cc->scope, t->supers[i]), t->supers[i]->line, t->supers[i]->col);
        for (int j = 0; j < t->supers[i]->ngargs; j++) check_type_ann(cc, t->supers[i]->gargs[j]);
    }
    for (int i = 0; i < t->nfields; i++) {
        if (names_tuple(cc, t->fields[i].type))                          /* TCE05018 at the DECL
                                                                          * site, not only on
                                                                          * construction */
            diag_at(cc, t->fields[i].type->line, t->fields[i].type->col, TC_RULE_TUPLE_MISPLACED_TYPE,
                    "a tuple cannot be a struct field type - destructure it first");
        check_type_ann(cc, t->fields[i].type);
    }
    for (int i = 0; i < t->nattrs; i++) {
        if (names_tuple(cc, t->attrs[i].type))
            diag_at(cc, t->attrs[i].type->line, t->attrs[i].type->col, TC_RULE_TUPLE_MISPLACED_TYPE,
                    "a tuple is a function's result only: not an attribute type");
        check_type_ann(cc, t->attrs[i].type);
    }
    for (int i = 0; i < t->nctors; i++)
        for (int j = 0; j < t->ctors[i].nparams; j++) {
            if (names_tuple(cc, t->ctors[i].params[j].type))
                diag_at(cc, t->ctors[i].params[j].type->line, t->ctors[i].params[j].type->col, TC_RULE_TUPLE_MISPLACED_TYPE,
                        "a tuple is a function's result only: not a constructor field type");
            check_type_ann(cc, t->ctors[i].params[j].type);
        }
    for (int i = 0; i < t->nmethods; i++) {   /* method sigs: the method's own generics aren't scope symbols here */
        tc_method *me = &t->methods[i];
        const void *sg = cc->ann_mgens; int sn = cc->ann_nmgens;
        if (me->ngenerics) { cc->ann_mgens = me->generics; cc->ann_nmgens = me->ngenerics; }
        check_generic_constraints(cc, me->generics, me->ngenerics, me->line, me->col);
        for (int j = 0; j < me->nparams; j++) { check_param_type(cc, me->params[j].type);
                                               check_type_ann(cc, me->params[j].type); }
        check_type_ann(cc, me->ret);
        if (me->ret_const && !me->body_expr && !me->body_block)
            diag_at(cc, me->line, me->col, TC_RULE_FUNCTION_INCOMPLETE_RESULT_TYPE, "'-> const' needs a body to infer from: write the result type");
        cc->ann_mgens = sg; cc->ann_nmgens = sn;
    }
}

void check_self_misuse(tc_check *cc, tc_type *t) {       /* TCE03008 */
    tc_type *s = find_self_type(t, 0);
    if (s) diag_at(cc, s->line, s->col, TC_RULE_TYPE_SELF_OUTSIDE,
                   "'Self' can only be used inside a class, interface, or implementation block");
}

/* A nullable applied to an already-nullable type (`T??`, directly or via an alias) → TCE30015. */
static void check_double_nullable(tc_check *cc, tc_scope *sc, tc_type *t) {
    if (!t || t->kind != TC_T_NULLABLE) return;
    if (tc_lower_type_scoped(cc->sem, sc, t->of)->kind == TCS_NULLABLE)
        diag_at(cc, t->line, t->col, TC_RULE_TYPE_REDUNDANT_NULLABLE, "doubly-nullable type (nullable of a nullable)");
}

/* Spec 3.1.11: a struct join's fields are the left side's then the right side's; a name on both sides
 * is an error unless the right side writes `@name: T`, which gives the left field the type T, a
 * subtype of the one it had. */
static void check_struct_join(tc_check *cc, tc_type *t) {
    const char *fn[TC_MAX_STRUCT_FIELDS]; int fl[TC_MAX_STRUCT_FIELDS]; tc_sem *ft[TC_MAX_STRUCT_FIELDS]; int fc = 0, over = 0;
    for (int i = 0; i < t->nlist; i++) {
        tc_sem *m = join_member_sem(cc, t->list[i]);
        if (m->kind != TCS_STRUCT) continue;
        const tc_type *written = t->list[i]->kind == TC_T_STRUCT ? t->list[i] : NULL;
        for (int j = 0; j < m->nmembers; j++) {
            const tc_field *f = written && j < written->nfields ? &written->fields[j] : NULL;
            uint32_t line = f ? f->line : t->line, col = f ? f->col : t->col;
            int found = -1;
            for (int k = 0; k < fc; k++)
                if (fl[k] == m->fnamelens[j] && memcmp(fn[k], m->fnames[j], (size_t)fl[k]) == 0) { found = k; break; }
            if (f && f->is_override) {
                if (found < 0)
                    diag_at(cc, line, col, TC_RULE_STRUCT_OVERRIDE_UNKNOWN_FIELD, "'@%.*s' overrides a field the left side of the join does not have", m->fnamelens[j], m->fnames[j]);
                else if (ft[found]->kind != TCS_ERROR && m->members[j]->kind != TCS_ERROR && !tc_sem_assignable(cc->sem, m->members[j], ft[found])) {
                    char have[128], want[128];
                    tc_sem_to_string(m->members[j], have, sizeof have); tc_sem_to_string(ft[found], want, sizeof want);
                    diag_at(cc, line, col, TC_RULE_STRUCT_OVERRIDE_NOT_SUBTYPE, "'@%.*s: %s' is not a subtype of the field's type '%s'", m->fnamelens[j], m->fnames[j], have, want);
                } else ft[found] = m->members[j];
            } else if (found >= 0)
                diag_at(cc, line, col, TC_RULE_STRUCT_DUPLICATE_JOIN_FIELD, "field '%.*s' is on both sides of the join: write '@%.*s: T' to override it", m->fnamelens[j], m->fnames[j], m->fnamelens[j], m->fnames[j]);
            else if (fc < TC_MAX_STRUCT_FIELDS) { fn[fc] = m->fnames[j]; fl[fc] = m->fnamelens[j]; ft[fc] = m->members[j]; fc++; }
            else over++;
        }
    }
    if (over)
        diag_at(cc, t->line, t->col, TC_RULE_STRUCT_FIELD_LIMIT, "this join has %d fields: a struct holds at most %d", fc + over, TC_MAX_STRUCT_FIELDS);
}

/* Does this expression / statement reference `this`? (for `this`-in-static-block → TCE33008) */
static int expr_uses_this(tc_expr *e) {
    if (!e) return 0;
    if (e->kind == TC_E_THIS) return 1;
    if (expr_uses_this(e->a) || expr_uses_this(e->b) || expr_uses_this(e->c)) return 1;
    for (int i = 0; i < e->nlist; i++) if (expr_uses_this(e->list[i])) return 1;
    for (int i = 0; i < e->ncases; i++) if (expr_uses_this(e->cases[i].body) || expr_uses_this(e->cases[i].guard)) return 1;
    return 0;
}

static int stmt_uses_this(tc_stmt *s) {
    if (!s) return 0;
    for (int i = 0; i < s->nstmts; i++) if (stmt_uses_this(s->stmts[i])) return 1;
    for (int i = 0; i < s->nvars; i++) if (expr_uses_this(s->vars[i].init)) return 1;
    if (expr_uses_this(s->expr) || expr_uses_this(s->cond) || expr_uses_this(s->update)) return 1;
    if (stmt_uses_this(s->then_s) || stmt_uses_this(s->else_s) || stmt_uses_this(s->init)) return 1;
    for (int i = 0; i < s->nscases; i++) if (stmt_uses_this(s->scases[i].body_block) || expr_uses_this(s->scases[i].body_expr)) return 1;
    return 0;
}

/* Does this expression mutate `this` — assign to `this.field`? */

static void expr_find_sc_assign(tc_check *cc, tc_expr *e, const char **names, int *lens, int n,
                                const char *cname, int clen, tc_rule code, const char *msg) {
    if (!e) return;
    if (e->kind == TC_E_ASSIGN && e->a && e->a->kind == TC_E_MEMBER && e->a->a) {
        tc_expr *recv = e->a->a;
        int recv_ok = recv->kind == TC_E_THIS ||
                      (recv->kind == TC_E_IDENT && recv->namelen == clen && memcmp(recv->name, cname, (size_t)clen) == 0);
        if (recv_ok)
            for (int i = 0; i < n; i++)
                if (e->a->namelen == lens[i] && memcmp(e->a->name, names[i], (size_t)lens[i]) == 0) {
                    diag_at(cc, e->line, e->col, code, msg, lens[i], names[i]);
                    break;
                }
    }
    expr_find_sc_assign(cc, e->a, names, lens, n, cname, clen, code, msg);
    expr_find_sc_assign(cc, e->b, names, lens, n, cname, clen, code, msg);
    expr_find_sc_assign(cc, e->c, names, lens, n, cname, clen, code, msg);
    for (int i = 0; i < e->nlist; i++) expr_find_sc_assign(cc, e->list[i], names, lens, n, cname, clen, code, msg);
    for (int i = 0; i < e->ncases; i++)
        { expr_find_sc_assign(cc, e->cases[i].body, names, lens, n, cname, clen, code, msg); expr_find_sc_assign(cc, e->cases[i].guard, names, lens, n, cname, clen, code, msg); }
    if (e->block) stmt_find_sc_assign(cc, e->block, names, lens, n, cname, clen, code, msg);   /* lambda / do body */
}

static void stmt_find_sc_assign(tc_check *cc, tc_stmt *s, const char **names, int *lens, int n,
                                const char *cname, int clen, tc_rule code, const char *msg) {
    if (!s) return;
    for (int i = 0; i < s->nstmts; i++) stmt_find_sc_assign(cc, s->stmts[i], names, lens, n, cname, clen, code, msg);
    for (int i = 0; i < s->nvars; i++) expr_find_sc_assign(cc, s->vars[i].init, names, lens, n, cname, clen, code, msg);
    expr_find_sc_assign(cc, s->expr, names, lens, n, cname, clen, code, msg);
    expr_find_sc_assign(cc, s->cond, names, lens, n, cname, clen, code, msg);
    expr_find_sc_assign(cc, s->update, names, lens, n, cname, clen, code, msg);
    stmt_find_sc_assign(cc, s->then_s, names, lens, n, cname, clen, code, msg);
    stmt_find_sc_assign(cc, s->else_s, names, lens, n, cname, clen, code, msg);
    stmt_find_sc_assign(cc, s->init, names, lens, n, cname, clen, code, msg);
    for (int i = 0; i < s->nscases; i++)
        { stmt_find_sc_assign(cc, s->scases[i].body_block, names, lens, n, cname, clen, code, msg); expr_find_sc_assign(cc, s->scases[i].body_expr, names, lens, n, cname, clen, code, msg); }
    if (s->fndecl) {
        stmt_find_sc_assign(cc, s->fndecl->body_block, names, lens, n, cname, clen, code, msg);
        expr_find_sc_assign(cc, s->fndecl->body_expr, names, lens, n, cname, clen, code, msg);
    }
}

static void check_class_supers(tc_check *cc, tc_decl *d) {   /* a class's supertypes are interfaces and impl bundles → TCE33017 */
    tc_type *b = d->aliased;
    if (!b || b->kind != TC_T_CLASS) return;
    for (int i = 0; i < b->nsupers; i++) {
        tc_sem *sm = tc_lower_type_scoped(cc->sem, cc->scope, b->supers[i]);
        if (!sm || sm->kind == TCS_ERROR || sm->kind == TCS_ANY || sm->kind == TCS_NAMED) continue;
        tc_decl *sd = sm->kind == TCS_NOMINAL ? (tc_decl *)sm->decl : NULL;
        if (sd && sd->kind == TC_D_TYPE && sd->aliased &&
            (sd->aliased->kind == TC_T_INTERFACE || sd->aliased->kind == TC_T_IMPL)) continue;
        if (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_CLASS)
            diag_at(cc, d->line, d->col, TC_RULE_CLASS_INVALID_SUPERTYPE,
                    "class '%.*s' cannot have class '%.*s' as a supertype — classes have no inheritance; implement interfaces or reuse impl bundles",
                    d->namelen, d->name, sd->namelen, sd->name);
        else {
            char have[128]; tc_sem_to_string(sm, have, sizeof have);
            diag_at(cc, d->line, d->col, TC_RULE_CLASS_INVALID_SUPERTYPE,
                    "class '%.*s' lists '%s' as a supertype: a class's supertypes are interfaces", d->namelen, d->name, have);
        }
    }
}

/* Spec 3.1.17: two fields cannot share a name, and a field cannot share a name with a method → TCE33006. */
static void check_class_member_names(tc_check *cc, tc_decl *d) {
    tc_type *b = d->aliased;
    if (!b || (b->kind != TC_T_CLASS && b->kind != TC_T_IMPL)) return;
    for (int i = 0; i < b->nattrs; i++) {
        tc_attr *a = &b->attrs[i];
        if (!a->name) continue;
        for (int j = 0; j < i; j++)
            if (b->attrs[j].name && name_eq(b->attrs[j].name, b->attrs[j].namelen, a->name, a->namelen)) {
                diag_at(cc, a->line, a->col, TC_RULE_CLASS_DUPLICATE_MEMBER, "duplicate attribute '%.*s'", a->namelen, a->name);
                break;
            }
        for (int m = 0; m < b->nmethods; m++)
            if (tc_method_answers_to(&b->methods[m], a->name, a->namelen)) {
                diag_at(cc, b->methods[m].line, b->methods[m].col, TC_RULE_CLASS_DUPLICATE_MEMBER,
                        "method '%.*s' shares its name with an attribute", a->namelen, a->name);
                break;
            }
    }
}

static int stmt_returns_value(const tc_stmt *s) {
    if (!s) return 0;
    if (s->kind == TC_S_RETURN) return s->expr != NULL;
    for (int i = 0; i < s->nstmts; i++) if (stmt_returns_value(s->stmts[i])) return 1;
    if (stmt_returns_value(s->then_s) || stmt_returns_value(s->else_s) || stmt_returns_value(s->init)) return 1;
    for (int i = 0; i < s->nscases; i++) if (stmt_returns_value(s->scases[i].body_block)) return 1;
    return 0;
}

/* Spec 3.1.17: `init` is an instance method without type parameters whose result is void → TCE33015. */
static void check_init_shape(tc_check *cc, tc_decl *d) {
    tc_type *b = d->aliased;
    if (!b || b->kind != TC_T_CLASS) return;
    for (int i = 0; i < b->nmethods; i++) {
        tc_method *me = &b->methods[i];
        if (!name_eq(me->name, me->namelen, "init", 4)) continue;
        if (me->is_static) diag_at(cc, me->line, me->col, TC_RULE_CLASS_BAD_INIT, "'init' cannot be static: it initializes a fresh instance");
        if (!me->is_static && me->is_pure) diag_at(cc, me->line, me->col, TC_RULE_CLASS_BAD_INIT, "declare the initializer with 'mut fn init'");
        if (me->ngenerics > 0) diag_at(cc, me->line, me->col, TC_RULE_CLASS_BAD_INIT, "'init' cannot declare type parameters: it may use the class's");
        if (me->ret) {
            tc_sem *r = tc_lower_type_scoped(cc->sem, cc->scope, me->ret);
            if (r && r->kind != TCS_VOID && r->kind != TCS_ERROR)
                diag_at(cc, me->ret->line, me->ret->col, TC_RULE_CLASS_BAD_INIT, "'init' returns nothing: its result is void");
        } else if (me->body_block && stmt_returns_value(me->body_block))
            diag_at(cc, me->line, me->col, TC_RULE_CLASS_BAD_INIT, "'init' returns nothing: a 'return' in it carries no value");
    }
}

static void check_static_const_assigns(tc_check *cc, tc_decl *d) {
    tc_type *b = d->aliased;
    if (!b || b->kind != TC_T_CLASS || b->nattrs == 0) return;
    static const char *const after = "cannot assign to static attribute '%.*s' - it gets its one value from its initializer or the first static block";
    static const char *const given = "cannot assign to static attribute '%.*s' - its initializer gave it its one value";
    const char **names = malloc(sizeof(*names) * (size_t)b->nattrs);
    int *lens = malloc(sizeof(*lens) * (size_t)b->nattrs);
    if (!names || !lens) abort();
    int n = 0, ninit = 0;
    for (int i = 0; i < b->nattrs; i++)
        if (b->attrs[i].is_static && b->attrs[i].init) { names[n] = b->attrs[i].name; lens[n] = b->attrs[i].namelen; n++; }
    ninit = n;
    for (int i = 0; i < b->nattrs; i++)
        if (b->attrs[i].is_static && !b->attrs[i].init) { names[n] = b->attrs[i].name; lens[n] = b->attrs[i].namelen; n++; }
    for (int i = 0; n > 0 && i < b->nmethods; i++) {  /* a static attribute assigned in any method → TCE09040 */
        stmt_find_sc_assign(cc, b->methods[i].body_block, names, lens, n, d->name, d->namelen, TC_RULE_ASSIGN_CONST, after);
        expr_find_sc_assign(cc, b->methods[i].body_expr, names, lens, n, d->name, d->namelen, TC_RULE_ASSIGN_CONST, after);
    }
    if (ninit > 0 && b->n_static_blocks > 0)         /* …or, having an initializer, in the first static block */
        stmt_find_sc_assign(cc, b->static_blocks[0], names, lens, ninit, d->name, d->namelen, TC_RULE_ASSIGN_CONST, given);
    for (int i = 1; n > 0 && i < b->n_static_blocks; i++)     /* …or in any static block after the first */
        stmt_find_sc_assign(cc, b->static_blocks[i], names, lens, n, d->name, d->namelen, TC_RULE_ASSIGN_CONST, after);
    free(names); free(lens);
}

/* Spec 3.1.17: the static attributes and static blocks of a class run in written order. `def` are
 * the attributes that have their value on every path to this point, `may` those that have it on
 * some path. An attribute is read only when it has its value (TCE33012), is given its value once
 * (TCE09040), and has it when the class's static initialization ends (TCE33013). */
typedef struct { tc_check *cc; tc_decl *d; tc_type *b; uint64_t def, may; int loops; } static_init;

static void static_init_stmt(static_init *x, tc_stmt *s);

static int static_init_attr(const static_init *x, const tc_expr *e) {
    if (!e || e->kind != TC_E_MEMBER || !e->a || e->a->kind != TC_E_IDENT || !name_eq(e->a->name, e->a->namelen, x->d->name, x->d->namelen)) return -1;
    for (int i = 0; i < x->b->nattrs && i < 64; i++)
        if (x->b->attrs[i].is_static && name_eq(x->b->attrs[i].name, x->b->attrs[i].namelen, e->name, e->namelen)) return i;
    return -1;
}

static void static_init_expr(static_init *x, tc_expr *e) {
    if (!e || e->kind == TC_E_LAMBDA) return;              /* a function value's body runs when it is called */
    int at = e->kind == TC_E_ASSIGN && e->op == TC_TOK_ASSIGN ? static_init_attr(x, e->a) : -1;
    if (at >= 0 && !x->b->attrs[at].init) {
        uint64_t bit = 1ull << at;
        static_init_expr(x, e->b);
        if ((x->may & bit) || x->loops)
            diag_general(x->cc, e->line, e->col, TC_RULE_ASSIGN_CONST, "cannot assign to static attribute '%.*s' - it is given its one value once", x->b->attrs[at].namelen, x->b->attrs[at].name);
        x->may |= bit;
        if (!x->loops) x->def |= bit;
        return;
    }
    at = static_init_attr(x, e);
    if (at >= 0) {
        if (!(x->def & (1ull << at)))
            diag(x->cc, e, TC_RULE_CLASS_STATIC_USED_BEFORE_INITIALIZED, "static attribute '%.*s' is read before it has its value", x->b->attrs[at].namelen, x->b->attrs[at].name);
        return;
    }
    static_init_expr(x, e->a); static_init_expr(x, e->b);
    if (e->kind != TC_E_ASSIGN) static_init_expr(x, e->c);
    for (int i = 0; i < e->nlist; i++) static_init_expr(x, e->list[i]);
    for (int i = 0; i < e->ncases; i++) { static_init_expr(x, e->cases[i].guard); static_init_expr(x, e->cases[i].body); }
    static_init_stmt(x, e->block);
}

static void static_init_stmt(static_init *x, tc_stmt *s) {
    if (!s) return;
    uint64_t def, may;
    switch (s->kind) {
        case TC_S_BLOCK: for (int i = 0; i < s->nstmts; i++) static_init_stmt(x, s->stmts[i]); break;
        case TC_S_LET: for (int i = 0; i < s->nvars; i++) static_init_expr(x, s->vars[i].init); break;
        case TC_S_EXPR: static_init_expr(x, s->expr); break;
        case TC_S_RETURN: static_init_expr(x, s->expr); x->def = ~0ull; break;      /* nothing after it runs on this path */
        case TC_S_IF:
            static_init_expr(x, s->cond);
            def = x->def; may = x->may;
            static_init_stmt(x, s->then_s);
            { uint64_t d1 = x->def, m1 = x->may;
              x->def = def; x->may = may;
              static_init_stmt(x, s->else_s);
              x->def &= d1; x->may |= m1; }
            break;
        case TC_S_WHILE: case TC_S_DOWHILE: case TC_S_FOR: case TC_S_FOREACH:
            static_init_stmt(x, s->init);
            static_init_expr(x, s->iter); static_init_expr(x, s->iter_end); static_init_expr(x, s->iter_step);
            def = x->def;
            x->loops++;
            static_init_expr(x, s->cond); static_init_stmt(x, s->then_s); static_init_expr(x, s->update);
            x->loops--;
            x->def = def;                                    /* the body may not run */
            break;
        case TC_S_MATCH: case TC_S_SELECT:
            static_init_expr(x, s->cond);
            def = x->def; may = x->may;
            { uint64_t all = ~0ull, some = may;
              for (int i = 0; i < s->nscases; i++) {
                  x->def = def; x->may = may;
                  static_init_expr(x, s->scases[i].guard); static_init_expr(x, s->scases[i].body_expr); static_init_stmt(x, s->scases[i].body_block);
                  all &= x->def; some |= x->may;
              }
              x->def = s->kind == TC_S_MATCH && s->exhaustive && s->nscases > 0 ? all : def; x->may = some; }
            break;
        case TC_S_BREAK: case TC_S_CONTINUE: case TC_S_FNDECL: case TC_S_ERROR: break;
    }
}

static void check_static_init_order(tc_check *cc, tc_decl *d) {
    tc_type *b = d->aliased;
    if (!b || b->kind != TC_T_CLASS || b->nattrs > 64) return;
    static_init x = { cc, d, b, 0, 0, 0 };
    struct { uint32_t line, col; int attr, block; } items[72], t;
    int n = 0;
    for (int i = 0; i < b->nattrs; i++)
        if (b->attrs[i].is_static) { items[n].line = b->attrs[i].line; items[n].col = b->attrs[i].col; items[n].attr = i; items[n].block = -1; n++; }
    if (!n) return;
    for (int i = 0; i < b->n_static_blocks; i++)
        if (b->static_blocks[i]) { items[n].line = b->static_blocks[i]->line; items[n].col = b->static_blocks[i]->col; items[n].attr = -1; items[n].block = i; n++; }
    for (int i = 1; i < n; i++) {
        int j = i;
        for (t = items[i]; j > 0 && (items[j - 1].line > t.line || (items[j - 1].line == t.line && items[j - 1].col > t.col)); j--) items[j] = items[j - 1];
        items[j] = t;
    }
    for (int i = 0; i < n; i++) {
        if (items[i].block >= 0) { static_init_stmt(&x, b->static_blocks[items[i].block]); continue; }
        tc_attr *at = &b->attrs[items[i].attr];
        if (!at->init) continue;
        static_init_expr(&x, at->init);
        x.def |= 1ull << items[i].attr; x.may |= 1ull << items[i].attr;
    }
    for (int i = 0; i < b->nattrs; i++)
        if (b->attrs[i].is_static && !b->attrs[i].init && !(x.def & (1ull << i)))
            diag_at(cc, b->attrs[i].line, b->attrs[i].col, TC_RULE_CLASS_UNINITIALIZED_STATIC,
                    "static attribute '%.*s' has no value when its class's static initialization ends: give it an initializer or assign it on every path of the first static block",
                    b->attrs[i].namelen, b->attrs[i].name);
}

static void expr_find_attr_ref(tc_check *cc, tc_expr *e, const char **names, int *lens, int n) {
    if (!e) return;
    if (e->kind == TC_E_IDENT) {
        for (int i = 0; i < n; i++)
            if (e->namelen == lens[i] && memcmp(e->name, names[i], (size_t)lens[i]) == 0) {
                diag(cc, e, TC_RULE_CLASS_STATIC_INSTANCE_ACCESS, "cannot access instance attribute '%.*s' in a static block", lens[i], names[i]);
                break;
            }
        return;
    }
    expr_find_attr_ref(cc, e->a, names, lens, n);
    expr_find_attr_ref(cc, e->b, names, lens, n);
    expr_find_attr_ref(cc, e->c, names, lens, n);
    for (int i = 0; i < e->nlist; i++) expr_find_attr_ref(cc, e->list[i], names, lens, n);
    for (int i = 0; i < e->ncases; i++) { expr_find_attr_ref(cc, e->cases[i].body, names, lens, n); expr_find_attr_ref(cc, e->cases[i].guard, names, lens, n); }
    if (e->block) stmt_find_attr_ref(cc, e->block, names, lens, n);
}

static void stmt_find_attr_ref(tc_check *cc, tc_stmt *s, const char **names, int *lens, int n) {
    if (!s) return;
    for (int i = 0; i < s->nstmts; i++) stmt_find_attr_ref(cc, s->stmts[i], names, lens, n);
    for (int i = 0; i < s->nvars; i++) expr_find_attr_ref(cc, s->vars[i].init, names, lens, n);
    expr_find_attr_ref(cc, s->expr, names, lens, n);
    expr_find_attr_ref(cc, s->cond, names, lens, n);
    expr_find_attr_ref(cc, s->update, names, lens, n);
    stmt_find_attr_ref(cc, s->then_s, names, lens, n);
    stmt_find_attr_ref(cc, s->else_s, names, lens, n);
    stmt_find_attr_ref(cc, s->init, names, lens, n);
    for (int i = 0; i < s->nscases; i++) { stmt_find_attr_ref(cc, s->scases[i].body_block, names, lens, n); expr_find_attr_ref(cc, s->scases[i].body_expr, names, lens, n); }
}

static void check_static_attr_refs(tc_check *cc, tc_decl *d) {
    tc_type *b = d->aliased;
    if (!b || b->kind != TC_T_CLASS || b->n_static_blocks == 0) return;
    const char *names[64]; int lens[64], n = 0;
    for (int i = 0; i < b->nattrs && n < 64; i++)
        if (!b->attrs[i].is_static) { names[n] = b->attrs[i].name; lens[n] = b->attrs[i].namelen; n++; }
    if (n == 0) return;
    for (int i = 0; i < b->n_static_blocks; i++)
        stmt_find_attr_ref(cc, b->static_blocks[i], names, lens, n);
}

/* Pre-pass validation of a top-level or namespace-level `let` (TCE04001: a module-level variable must be const;
 * TCE02001: a global colliding with a fn/type name). */
static void pre_check_var_decl(tc_check *cc, tc_module *m, tc_decl *d) {
    if (d->kind == TC_D_LET)
        for (int v = 0; v < d->nvars; v++) {
            const char *vn = d->vars[v].dkind && d->vars[v].ndelems ? d->vars[v].delems[0] : d->vars[v].name;
            int vl = d->vars[v].dkind && d->vars[v].ndelems ? d->vars[v].delemlens[0] : d->vars[v].namelen;
            if (!d->vars[v].is_const && vn)
                diag_at(cc, d->line, d->col, TC_RULE_GLOBAL_NOT_CONST, "global variable '%.*s' must be declared const", vl, vn);
            if (!d->vars[v].init && vn)   /* TCE04005 */
                diag_at(cc, d->line, d->col, TC_RULE_VARIABLE_MISSING_INITIALIZER, "variable '%.*s' must have an initializer", vl, vn);
        }
    if (d->kind == TC_D_NAMESPACE)                           /* namespace-level lets: same global strictness */
        for (int sk = 0; sk < d->nsubdecls; sk++) {
            tc_decl *sd = d->subdecls[sk];
            if (!sd || sd->kind != TC_D_LET) continue;
            for (int v = 0; v < sd->nvars; v++) {
                const char *vn = sd->vars[v].dkind && sd->vars[v].ndelems ? sd->vars[v].delems[0] : sd->vars[v].name;
                int vl = sd->vars[v].dkind && sd->vars[v].ndelems ? sd->vars[v].delemlens[0] : sd->vars[v].namelen;
                if (!sd->vars[v].is_const && vn)
                    diag_at(cc, sd->line, sd->col, TC_RULE_GLOBAL_NOT_CONST, "namespace variable '%.*s' must be declared const", vl, vn);
                if (!sd->vars[v].init && sd->vars[v].name && sd->vars[v].dkind == 0)
                    diag_at(cc, sd->line, sd->col, TC_RULE_VARIABLE_MISSING_INITIALIZER, "variable '%.*s' must have an initializer", sd->vars[v].namelen, sd->vars[v].name);
            }
        }
}

/* Pre-pass validation of a `prototype T { … }` declaration (TCE08003 generics, TCE08002 duplicate, TCE08005 statics,
 * TCE30001 generic return). `i` is the declaration index: the duplicate scan looks only at EARLIER declarations,
 * so the diagnostic lands on the second prototype, not the first. */
static void pre_check_prototype_decl(tc_check *cc, tc_module *m, int i, tc_decl *d) {
    if (d->kind == TC_D_PROTOTYPE && d->name) {              /* `prototype T { … }` declaration validation */
        if (d->ngenerics > 0)                                /* generic params on a prototype are not supported */
            diag_at(cc, d->line, d->col, TC_RULE_PROTOTYPE_GENERIC, "generic parameters on prototype declarations are not supported");
        for (int k = 0; k < d->nmethods; k++)                /* a method is never a coroutine function */
            if (d->methods[k].is_cfn)
                diag_at(cc, d->methods[k].line, d->methods[k].col, TC_RULE_CLASS_COROUTINE_METHOD,
                        "method '%.*s' is declared with 'cfn': a method is declared with 'fn', coroutine methods are not supported",
                        d->methods[k].namelen, d->methods[k].name);
        for (int j = 0; j < i; j++) {                        /* a duplicate prototype for the same struct */
            tc_decl *o = m->decls[j];
            if (o && o->kind == TC_D_PROTOTYPE && o->name && name_eq(o->name, o->namelen, d->name, d->namelen) &&
                (o->src_path == d->src_path || (proto_target_decl(cc, o) && proto_target_decl(cc, o) == proto_target_decl(cc, d))))
                { diag_at(cc, d->line, d->col, TC_RULE_PROTOTYPE_DUPLICATE, "duplicate prototype for struct '%.*s'", d->namelen, d->name); break; }
        }
        tc_sym *ts = cc->scope ? tc_scope_lookup(cc->scope, d->name, d->namelen) : NULL;   /* target must be a struct */
        if (!ts || ts->kind != TC_SYM_TYPE)
            diag_at(cc, d->line, d->col, TC_RULE_TYPE_NOT_A_TYPE, "prototype target '%.*s' is not a type", d->namelen, d->name);
        else if (!name_visible(cc, ts))
            diag_at(cc, d->line, d->col, TC_RULE_TYPE_NOT_A_TYPE, "type '%.*s' is defined in another module and not imported here", d->namelen, d->name);
        tc_decl *target = ts && ts->kind == TC_SYM_TYPE ? ts->decl : NULL;
        for (int depth = 0; target && target->kind == TC_D_TYPE && target->aliased &&
                            target->aliased->kind == TC_T_NAME && depth < 16; depth++) {
            tc_type *an = target->aliased;
            tc_sym *as = tc_scope_lookup(decl_home_scope(cc, target), an->name, an->namelen);
            target = as && as->kind == TC_SYM_TYPE && as->decl != target ? as->decl : NULL;
        }
        tc_type *target_struct = target && target->kind == TC_D_TYPE && target->aliased &&
                                 target->aliased->kind == TC_T_STRUCT ? target->aliased : NULL;
        if (target && target->kind == TC_D_TYPE && target->aliased && !target_struct && target->aliased->kind != TC_T_NAME)
            diag_at(cc, d->line, d->col, TC_RULE_PROTOTYPE_NOT_A_STRUCT, "prototype target '%.*s' is not a struct type", d->namelen, d->name);
        for (int k = 0; k < d->nmethods; k++)                /* static methods are not allowed in struct prototypes */
            if (d->methods[k].is_static)
                { diag_at(cc, d->methods[k].line, d->methods[k].col, TC_RULE_PROTOTYPE_STATIC_METHOD, "static methods are not allowed in struct prototypes"); break; }
        for (int k = 0; k < d->nmethods; k++) {
            tc_method *me = &d->methods[k];
            if (me->is_override)
                diag_at(cc, me->line, me->col, TC_RULE_PROTOTYPE_OVERRIDE, "prototype method '%.*s' overrides nothing: 'override' is not allowed here", me->namelen, me->name);
            for (int fi = 0; target_struct && fi < target_struct->nfields; fi++)
                if (tc_method_answers_to(me, target_struct->fields[fi].name, target_struct->fields[fi].namelen)) {
                    diag_at(cc, me->line, me->col, TC_RULE_PROTOTYPE_METHOD_SHADOWS_FIELD, "prototype method '%.*s' has the name of a field of '%.*s'",
                            target_struct->fields[fi].namelen, target_struct->fields[fi].name, d->namelen, d->name);
                    break;
                }
        }
        /* a prototype method on a *generic* struct must return a value that *is* the generic type
         * for every instantiation — a concrete value where `T` is expected is TCE30001 (parametricity).
         * The walk stamps the body, so it runs as check_method does: in the prototype's home scope,
         * `this` the struct with its own parameters, the method current, its diagnostics kept. */
        if (ts && ts->decl && ts->decl->kind == TC_D_TYPE && ts->decl->aliased &&
            ts->decl->aliased->kind == TC_T_STRUCT && ts->decl->ngenerics > 0) {
            tc_decl *td = ts->decl;
            for (int k = 0; k < d->nmethods; k++) {
                tc_method *me = &d->methods[k];
                if (!me->ret || (!me->body_expr && !me->body_block)) continue;
                tc_scope *ps = tc_scope_new(cc->scratch, decl_home_scope(cc, d)); ps->fn_boundary = 1;
                tc_scope_add(ps, TC_SYM_TYPE, "Self", 4, td);
                bind_generics(cc, ps, td->generics, td->ngenerics);
                bind_generics(cc, ps, me->generics, me->ngenerics);
                for (int pi = 0; pi < me->nparams; pi++)
                    if (me->params[pi].name) { tc_sym *y = tc_scope_add(ps, TC_SYM_PARAM, me->params[pi].name, me->params[pi].namelen, NULL);
                        y->flow_origin = &me->params[pi];
                        y->type = me->params[pi].type ? tc_lower_type_scoped(cc->sem, ps, me->params[pi].type) : P(cc, TCS_ANY);
                        y->fixed = !me->params[pi].is_mut; }
                tc_sem *retty = tc_lower_type_scoped(cc->sem, ps, me->ret);
                void *saveThis = cc->this_type; cc->this_type = self_nominal(cc, ps, td);   /* `this` = P<T>, its fields through the struct */
                void *saveMeth = cc->cur_method; cc->cur_method = me;
                void *saveRet = cc->cur_ret; cc->cur_ret = retty;   /* `return`s and lambda bodies see the declared result, as in check_method */
                tc_scope *savesc = cc->scope; cc->scope = ps;
                if (me->body_expr) type_of(cc, me->body_expr);  /* the body's diagnostics, parametricity included, are check_method's and check_s_return's */
                else {
                    check_block_in(cc, me->body_block, ps, retty);
                }
                cc->this_type = saveThis; cc->cur_method = saveMeth; cc->cur_ret = saveRet; cc->scope = savesc;
            }
        }
    }
}

/* Native headers have unique names, explicit types and no defaults. */
static void pre_check_extern_decl(tc_check *cc, tc_decl *d) {
    if (!d) return;
    if (d->kind == TC_D_NAMESPACE) {
        for (int i = 0; i < d->nsubdecls; i++) pre_check_extern_decl(cc, d->subdecls[i]);
        return;
    }
    if (d->kind != TC_D_EXTERN) return;
    tc_scope *saved_scope = cc->scope;
    const char *saved_src = tc_scope_cur_src();
    if (d->src_path) enter_decl_src(cc, d);
    cc->scope = decl_home_scope(cc, d);
    for (int mi = 0; mi < d->nmethods; mi++) {
        tc_method *me = &d->methods[mi];
        for (int before = 0; before < mi; before++) {
            tc_method *previous = &d->methods[before];
            if (me->name && previous->name && name_eq(me->name, me->namelen, previous->name, previous->namelen)) {
                diag_at(cc, me->line, me->col, TC_RULE_DECL_DUPLICATE_NAME, "duplicate extern member '%.*s'", me->namelen, me->name);
                break;
            }
        }
        for (int pi = 0; pi < me->nparams; pi++) {
            tc_param *param = &me->params[pi];
            for (int before = 0; before < pi; before++) {
                tc_param *previous = &me->params[before];
                if (param->name && previous->name && name_eq(param->name, param->namelen, previous->name, previous->namelen)) {
                    diag_at(cc, me->line, me->col, TC_RULE_FUNCTION_DUPLICATE_PARAMETER, "duplicate parameter '%.*s'", param->namelen, param->name);
                    break;
                }
            }
            if (param->def)
                diag_at(cc, me->line, me->col, TC_RULE_EXTERN_DEFAULT_VALUE, "extern parameter '%.*s' cannot have a default value", param->namelen, param->name ? param->name : "");
            if (!param->type) {
                diag_at(cc, me->line, me->col, TC_RULE_FUNCTION_UNTYPED_PARAMETER, "extern parameter '%.*s' requires a type", param->namelen, param->name ? param->name : "");
                continue;
            }
            check_type_ann(cc, param->type);
            check_param_type(cc, param->type);
            tc_sem *pt = tc_lower_type_scoped(cc->sem, cc->scope, param->type);
            int fault = ffi_param_fault(cc, pt);
            if (fault == FFI_NULLABLE_BASIC)
                diag_at(cc, me->line, me->col, TC_RULE_EXTERN_NULLABLE_BASIC, "FFI parameter '%.*s' holds a nullable basic type", param->namelen, param->name ? param->name : "");
            else if (fault)
                diag_at(cc, me->line, me->col, TC_RULE_EXTERN_PARAMETER_TYPE, "FFI parameter '%.*s' has a type with no native representation", param->namelen, param->name ? param->name : "");
        }
        if (!me->ret)
            diag_at(cc, me->line, me->col, TC_RULE_EXTERN_MISSING_RESULT_TYPE, "extern member '%.*s' requires a result type", me->namelen, me->name ? me->name : "");
        else {
            check_type_ann(cc, me->ret);
            tc_sem *rt = tc_lower_type_scoped(cc->sem, cc->scope, me->ret);
            int fault = ffi_result_fault(cc, rt);
            if (fault == FFI_NULLABLE_BASIC) diag_at(cc, me->line, me->col, TC_RULE_EXTERN_NULLABLE_BASIC, "FFI result holds a nullable basic type");
            else if (fault) diag_at(cc, me->line, me->col, TC_RULE_EXTERN_RESULT_TYPE, "FFI result has a type with no native representation");
        }
    }
    cc->scope = saved_scope;
    leave_decl_src(cc, saved_src);
}

/* One `impl X(…, field, …)` binding of the requirement `ia` to the host field named `hn`: the field exists;
 * static binds static and instance binds instance (TCE33019); a writable requirement has the field's very
 * type (TCE30001) and never a const field (TCE33018); a const requirement takes a conversion-free fit. */
static void check_impl_binding(tc_check *cc, tc_decl *d, tc_type *cb, tc_type *sup, tc_sem *adopted, tc_decl *sd, tc_attr *ia, const char *hn, int hl) {
    uint32_t line = sup->line ? sup->line : d->line, col = sup->line ? sup->col : d->col;
    tc_attr *host = NULL;
    for (int ca = 0; ca < cb->nattrs && !host; ca++)
        if (name_eq(cb->attrs[ca].name, cb->attrs[ca].namelen, hn, hl)) host = &cb->attrs[ca];
    if (!host) {
        diag_at(cc, line, col, TC_RULE_MEMBER_UNKNOWN, "impl '%.*s' binds '%.*s', which is not a field of this class", sd->namelen, sd->name, hl, hn);
        return;
    }
    if ((ia->is_static != 0) != (host->is_static != 0)) {
        diag_at(cc, line, col, TC_RULE_IMPL_STORAGE_KIND, "impl binding '%.*s': a%s requirement binds only a%s field",
                hl, hn, ia->is_static ? " static" : "n instance", ia->is_static ? " static" : "n instance");
        return;
    }
    if (!ia->is_const && host->is_const) {
        diag_at(cc, line, col, TC_RULE_IMPL_CONST_BINDING, "impl binding '%.*s': a writable requirement cannot bind a const field", hl, hn);
        return;
    }
    if (!ia->type || (!host->type && !host->init)) return;
    tc_sem *it = lower_decl_type(cc, sd, ia->type);
    tc_gbind ab[TC_MAX_GENERICS]; int nab = nominal_arg_binds(adopted, ab);
    if (it && nab > 0) it = tc_subst(cc->sem, it, ab, nab);
    tc_sem *ht = host->type ? tc_lower_type_scoped(cc->sem, cc->scope, host->type) : attr_type(cc, d, host);
    int open = sd->ngenerics > 0 && nab == 0;
    if (it->kind == TCS_ANY || it->kind == TCS_ERROR || ht->kind == TCS_ANY || ht->kind == TCS_ERROR) return;
    if (open && tc_sem_contains_named(it)) return;
    int fits = ia->is_const ? prove_type_ctx(cc, ht, it, TC_REL_CONVERSION_FREE) : it == ht;
    if (!fits) {
        diag_at(cc, line, col, TC_RULE_TYPE_MISMATCH, ia->is_const ? "impl binding '%.*s': the field does not fit the const requirement without a conversion"
                                                              : "impl binding '%.*s': a writable requirement needs the field's very type", hl, hn);
        diag_explain(cc, ht, it);
    }
}

/* Does a static member of the impl `sd` use its type parameter `g`? */
static int impl_static_uses_param(const tc_decl *sd, int g) {
    const char *gn = sd->generics[g].name; int gl = sd->generics[g].namelen;
    for (int a = 0; a < sd->aliased->nattrs; a++)
        if (sd->aliased->attrs[a].is_static && type_refs_name(sd->aliased->attrs[a].type, gn, gl, 0)) return 1;
    for (int m = 0; m < sd->aliased->nmethods; m++) {
        const tc_method *me = &sd->aliased->methods[m];
        if (!me->is_static) continue;
        if (type_refs_name(me->ret, gn, gl, 0)) return 1;
        for (int p = 0; p < me->nparams; p++) if (type_refs_name(me->params[p].type, gn, gl, 0)) return 1;
    }
    return 0;
}

/* TCE33009: a static member an adoption supplies cannot depend on a type parameter of the host class,
 * also through the arguments of a generic impl (spec 3.1.18.4). */
static void check_impl_static_args(tc_check *cc, tc_decl *d, tc_type *sup, tc_decl *sd) {
    if (d->aliased->kind != TC_T_CLASS) return;
    for (int g = 0; g < sd->ngenerics && g < sup->ngargs; g++) {
        int host = 0;
        for (int h = 0; h < d->ngenerics && !host; h++)
            host = type_refs_name(sup->gargs[g], d->generics[h].name, d->generics[h].namelen, 0);
        if (!host || !impl_static_uses_param(sd, g)) continue;
        diag_at(cc, sup->line, sup->col, TC_RULE_CLASS_STATIC_TYPE_PARAMETER,
                "this adoption gives a static member of '%.*s' a type parameter of the class: a static member cannot depend on one",
                sd->namelen, sd->name);
        return;
    }
}

/* TCE33022: every `impl X` reuse bundle a class or impl lists as a supertype must resolve to an actual `impl`
 * declaration, and its required attributes must be present in the reusing body. */
static void pre_check_impl_bundles(tc_check *cc, tc_decl *d) {
    if (d->kind == TC_D_TYPE && d->aliased && d->aliased->n_impl_supers > 0) {   /* `impl X` reuse bundles must resolve to impls → TCE33022 */
        tc_type *cb = d->aliased;
        for (int s = cb->nsupers - cb->n_impl_supers; s < cb->nsupers; s++) {
            tc_sem *st = tc_lower_type_scoped(cc->sem, cc->scope, cb->supers[s]);
            if (st->kind == TCS_NOMINAL) {
                tc_decl *sd = (tc_decl *)st->decl;
                if (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind != TC_T_IMPL)
                    diag_at(cc, d->line, d->col, TC_RULE_IMPL_NOT_AN_IMPL, "'impl %.*s' is not an implementation reference", st->namelen, st->name);
                else if (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_IMPL) {
                    tc_type *sup = cb->supers[s];             /* TCE33031: `impl X(a, b)` binding arity; then each binding (spec 3.1.18.1-3) */
                    check_impl_static_args(cc, d, sup, sd);
                    if (sup->nimplb > 0 || sd->aliased->nattrs > 0) {
                        if (sup->nimplb != sd->aliased->nattrs)
                            diag_at(cc, d->line, d->col, TC_RULE_IMPL_BINDING_COUNT, "impl '%.*s' expects %d bound field(s), got %d",
                                    sd->namelen, sd->name, sd->aliased->nattrs, sup->nimplb);
                        else for (int bi = 0; bi < sup->nimplb; bi++)
                            check_impl_binding(cc, d, cb, sup, st, sd, &sd->aliased->attrs[bi], sup->implb[bi], sup->implblens[bi]);
                    }
                    tc_gbind ab[TC_MAX_GENERICS]; int nab = nominal_arg_binds(st, ab);
                    for (int im = 0; im < sd->aliased->nmethods; im++) {   /* a class method of the SAME SIGNATURE as an adopted one, not `override` → TCE33006 */
                        if (name_eq(sd->aliased->methods[im].name, sd->aliased->methods[im].namelen, "init", 4)) continue;
                        for (int cm = 0; cm < cb->nmethods; cm++)
                            if (!cb->methods[cm].is_override &&
                                methods_same_sig_at(cc, &sd->aliased->methods[im], sd, ab, nab, &cb->methods[cm], NULL, NULL, 0))
                                diag_at(cc, cb->methods[cm].line, cb->methods[cm].col, TC_RULE_CLASS_DUPLICATE_MEMBER, "duplicate class method '%.*s' (also provided by impl)", cb->methods[cm].namelen, cb->methods[cm].name);
                            else if (!cb->methods[cm].is_override &&
                                     methods_ambiguous_at(cc, &sd->aliased->methods[im], sd, ab, nab, &cb->methods[cm], NULL, NULL, 0))
                                diag_at(cc, cb->methods[cm].line, cb->methods[cm].col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD,
                                        "ambiguous overload '%.*s': it differs from a method of an adopted impl only in 'mut' or a top-level 'const'", cb->methods[cm].namelen, cb->methods[cm].name);
                    }
                }
            }
        }
    }
}

/* Interface-only declaration rules: TCE130 (`init` is reserved — an interface cannot declare one),
 * TCE30014 (inheritance cycle) and the shape of an interface. */
static void pre_check_interface_decl(tc_check *cc, tc_decl *d) {
    if (d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_INTERFACE) {   /* TCE130: 'init' is reserved */
        for (int mi = 0; mi < d->aliased->nmethods; mi++) {
            if (d->aliased->methods[mi].namelen == 4 && memcmp(d->aliased->methods[mi].name, "init", 4) == 0)
                diag_at(cc, d->line, d->col, TC_RULE_TCE130, "interface method cannot be named 'init'");
            for (int pi = 0; pi < d->aliased->methods[mi].nparams; pi++)   /* TCE05016: interface method default param */
                if (d->aliased->methods[mi].params[pi].def)
                    { diag_at(cc, d->aliased->methods[mi].line, d->aliased->methods[mi].col, TC_RULE_FUNCTION_INTERFACE_DEFAULT, "an interface method cannot declare a default parameter value"); break; }
            tc_method *me = &d->aliased->methods[mi];
            for (int pi = 0; pi < me->nparams; pi++)
                if (!me->params[pi].type && !me->params[pi].def)
                    diag_at(cc, me->line, me->col, TC_RULE_FUNCTION_UNTYPED_PARAMETER, "parameter '%.*s' has no type: write one",
                            me->params[pi].namelen, me->params[pi].name ? me->params[pi].name : "");
        }
        if (iface_cycle(cc, d, d, 0))                        /* TCE30014: interface inheritance cycle */
            diag_at(cc, d->line, d->col, TC_RULE_INTERFACE_INHERITANCE_CYCLE, "circular interface inheritance");
        check_interface_shape(cc, d->aliased);
    }
}

/* TCE33006: two reused `impl` bundles supplying the same method name — ambiguous unless the reusing body overrides it. */
static void pre_check_impl_method_conflicts(tc_check *cc, tc_decl *d) {
    if (d->kind == TC_D_TYPE && d->aliased &&        /* TCE33006: two reused impls supply the same method */
        (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_IMPL)) {
        tc_type *cb = d->aliased;
        for (int s1 = 0; s1 < cb->nsupers; s1++) {
            tc_sem *m1 = tc_lower_type_scoped(cc->sem, cc->scope, cb->supers[s1]);
            tc_decl *i1 = m1->kind == TCS_NOMINAL ? (tc_decl *)m1->decl : NULL;
            if (!i1 || i1->kind != TC_D_TYPE || !i1->aliased || i1->aliased->kind != TC_T_IMPL) continue;
            for (int s2 = s1 + 1; s2 < cb->nsupers; s2++) {
                tc_sem *m2 = tc_lower_type_scoped(cc->sem, cc->scope, cb->supers[s2]);
                tc_decl *i2 = m2->kind == TCS_NOMINAL ? (tc_decl *)m2->decl : NULL;
                if (!i2 || i2->kind != TC_D_TYPE || !i2->aliased || i2->aliased->kind != TC_T_IMPL) continue;
                tc_gbind b1[TC_MAX_GENERICS], b2[TC_MAX_GENERICS];
                int nb1 = nominal_arg_binds(m1, b1), nb2 = nominal_arg_binds(m2, b2);
                for (int a = 0; a < i1->aliased->nmethods; a++)
                    for (int b = 0; b < i2->aliased->nmethods; b++) {
                        tc_method *ma = &i1->aliased->methods[a];
                        if (methods_ambiguous_at(cc, ma, i1, b1, nb1, &i2->aliased->methods[b], i2, b2, nb2)) {
                            tc_type *at2 = cb->supers[s2];
                            diag_at(cc, at2->line ? at2->line : d->line, at2->line ? at2->col : d->col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD,
                                    "ambiguous overload '%.*s' from reused impls: the two differ only in 'mut' or a top-level 'const'", ma->namelen, ma->name);
                        }
                        if (!methods_same_sig_at(cc, ma, i1, b1, nb1, &i2->aliased->methods[b], i2, b2, nb2)) continue;   /* different signatures are overloads */
                        int overridden = 0;          /* a class-body override of that signature resolves the conflict */
                        for (int cm = 0; cm < cb->nmethods; cm++)
                            if (cb->methods[cm].is_override && methods_same_sig_at(cc, &cb->methods[cm], NULL, NULL, 0, ma, i1, b1, nb1)) { overridden = 1; break; }
                        if (!overridden) {
                            tc_type *at2 = cb->supers[s2];
                            diag_at(cc, at2->line ? at2->line : d->line, at2->line ? at2->col : d->col, TC_RULE_CLASS_DUPLICATE_MEMBER,
                                    "duplicate method '%.*s' from reused impls", ma->namelen, ma->name);
                        }
                    }
            }
        }
    }
}

/* A class against the interfaces it declares: TCE33027/069 (`override` is valid only where a supertype really
 * declares the method) and TCE30001 (the class must satisfy every interface method it promises — the PURE
 * contract check, over ALL same-name methods, not just the first). */
static void pre_check_class_contract(tc_check *cc, tc_decl *d) {
    if (d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_CLASS) {   /* TCE30001: pure interface contract */
        tc_type *cb = d->aliased;
        for (int cm = 0; cm < cb->nmethods; cm++)   /* TCE33027/069: `override` validity */
            if (cb->methods[cm].is_override && cb->methods[cm].name) {
                int st = class_override_status(cc, cb, &cb->methods[cm]);
                if (st == 0) diag_at(cc, cb->methods[cm].line, cb->methods[cm].col, TC_RULE_CLASS_OVERRIDE_NOTHING, "override method '%.*s' does not override any implementation method", cb->methods[cm].namelen, cb->methods[cm].name);
                else if (st == 2) diag_at(cc, cb->methods[cm].line, cb->methods[cm].col, TC_RULE_CLASS_OVERRIDE_MISMATCH, "override method '%.*s' signature does not match the implementation method", cb->methods[cm].namelen, cb->methods[cm].name);
            }
        for (int si = 0; si < cb->nsupers - cb->n_impl_supers; si++) {   /* an interface named by `impl` is refused (TCE33022), not checked */
            tc_sem *sm = tc_lower_type_scoped(cc->sem, cc->scope, cb->supers[si]);
            tc_decl *id = sm->kind == TCS_NOMINAL ? (tc_decl *)sm->decl : NULL;
            if (!id || id->kind != TC_D_TYPE || !id->aliased || id->aliased->kind != TC_T_INTERFACE) continue;
            for (int pm = 0; pm < id->aliased->nmethods; pm++) {
                tc_method *im = &id->aliased->methods[pm];
                char c0 = im->name && im->namelen ? im->name[0] : 0;
                tc_method *impl = NULL, *partial = NULL;               /* a non-local class-body implementation */
                for (int cm = 0; cm < cb->nmethods; cm++) {
                    if (cb->methods[cm].is_local || !tc_method_names_overlap(&cb->methods[cm], im)) continue;
                    if (tc_method_names_cover(&cb->methods[cm], im)) {
                        if (!impl || cb->methods[cm].nparams == im->nparams) impl = &cb->methods[cm];
                        tc_gbind binds[TC_MAX_GENERICS];
                        int nb = nominal_arg_binds(sm, binds);
                        if (methods_same_sig_at(cc, &cb->methods[cm], d, NULL, 0, im, id, binds, nb)) break;
                        continue;
                    }
                    if (!partial) partial = &cb->methods[cm];
                }
                if (!impl) {                                         /* else: provided by a reused impl super or a prototype? */
                    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') || c0 == '_')) continue;
                    int via = proto_method(cc, tc_sem_nominal(cc->sem, d, d->name, d->namelen), im->name, im->namelen) != NULL;
                    for (int sj = 0; sj < cb->nsupers && !via; sj++) {
                        tc_sem *sm2 = tc_lower_type_scoped(cc->sem, cc->scope, cb->supers[sj]);
                        tc_decl *id2 = sm2->kind == TCS_NOMINAL ? (tc_decl *)sm2->decl : NULL;
                        if (!id2 || id2->kind != TC_D_TYPE || !id2->aliased || id2->aliased->kind != TC_T_IMPL) continue;
                        for (int m2 = 0; m2 < id2->aliased->nmethods; m2++)
                            if (tc_method_names_cover(&id2->aliased->methods[m2], im)) { via = 1; break; }
                    }
                    if (!via && partial)
                        diag_at(cc, d->line, d->col, TC_RULE_TYPE_MISMATCH,
                                "method '%.*s' must declare every alias name of the interface method '%.*s' together, as one method",
                                partial->namelen, partial->name, im->namelen, im->name);
                    else if (!via) diag_at(cc, d->line, d->col, TC_RULE_TYPE_MISMATCH, "class must implement interface method '%.*s'", im->namelen, im->name);
                    continue;
                }
                if (!impl->is_override && impl->nparams == im->nparams && !tc_method_permissions_fit(impl, im))
                    diag_at(cc, d->line, d->col, TC_RULE_TYPE_MISMATCH,
                            "method '%.*s' does not satisfy the interface's mutation, flow or freshness contract", im->namelen, im->name);
            }
        }
    }
}

/* Pre-pass validation of a type declaration — class, interface, impl, variant. Every check here is a property of
 * the DECLARATION itself (its supertypes, its members, its template parameters), decidable before any body is inferred. */
static void pre_check_type_decl(tc_check *cc, tc_decl *d) {
    if (d->kind == TC_D_TYPE && d->aliased && d->aliased->static_block &&   /* TCE33008: `this` in a static block */
        stmt_uses_this(d->aliased->static_block))
        diag_at(cc, d->line, d->col, TC_RULE_CLASS_STATIC_INSTANCE_ACCESS, "cannot use 'this' in a static block");
    if (d->kind == TC_D_TYPE) check_static_attr_refs(cc, d);       /* TCE33008: instance attr in a static block */
    if (d->kind == TC_D_TYPE) check_class_supers(cc, d);           /* TCE33017: class supertype is a class */
    if (d->kind == TC_D_TYPE) check_class_member_names(cc, d);     /* TCE33006: a field named twice, or like a method */
    if (d->kind == TC_D_TYPE) check_init_shape(cc, d);             /* TCE33015: static, generic or value-returning init */
    if (d->kind == TC_D_TYPE) check_static_const_assigns(cc, d);   /* TCE196: static const assigned outside the first static block */
    if (d->kind == TC_D_TYPE) check_static_init_order(cc, d);
    pre_check_impl_bundles(cc, d);
    if (d->kind == TC_D_TYPE && d->aliased && d->ngenerics > 0 &&   /* TCE33009: static method using a class template param */
        d->aliased->kind == TC_T_CLASS)
        for (int mi = 0; mi < d->aliased->nmethods; mi++) {
            tc_method *me = &d->aliased->methods[mi];
            if (!me->is_static) continue;
            int bad = 0;
            for (int g = 0; g < d->ngenerics && !bad; g++) {
                int own = 0;
                for (int k = 0; k < me->ngenerics && !own; k++)
                    own = name_eq(me->generics[k].name, me->generics[k].namelen, d->generics[g].name, d->generics[g].namelen);
                if (own) continue;
                for (int pi = 0; pi < me->nparams && !bad; pi++)
                    if (type_refs_name(me->params[pi].type, d->generics[g].name, d->generics[g].namelen, 0)) bad = 1;
                if (type_refs_name(me->ret, d->generics[g].name, d->generics[g].namelen, 0)) bad = 1;
                if (body_expr_names(me->body_expr, d->generics[g].name, d->generics[g].namelen) ||
                    body_stmt_names(me->body_block, d->generics[g].name, d->generics[g].namelen)) bad = 1;
            }
            if (bad) diag_at(cc, me->line, me->col, TC_RULE_CLASS_STATIC_TYPE_PARAMETER, "static method cannot use a class template parameter");
        }
    pre_check_interface_decl(cc, d);
    if (d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_IMPL) {   /* TCE33030: impl requirement isn't an interface */
        for (int si = 0; si < d->aliased->nsupers; si++)
            if (tc_lower_type_scoped(cc->sem, cc->scope, d->aliased->supers[si])->kind == TCS_STRUCT)
                diag_at(cc, d->line, d->col, TC_RULE_IMPL_REQUIREMENT_NOT_INTERFACE, "implementation requirement is not an interface");
        for (int ai = 0; ai < d->aliased->nattrs; ai++)      /* TCE33018: a static requirement is const (spec 3.1.18.3) */
            if (d->aliased->attrs[ai].is_static && !d->aliased->attrs[ai].is_const)
                diag_at(cc, d->line, d->col, TC_RULE_IMPL_CONST_BINDING, "static requirement '%.*s' must be const: a static binding grants no write",
                        d->aliased->attrs[ai].namelen, d->aliased->attrs[ai].name);
        for (int mi = 0; mi < d->aliased->nmethods; mi++)    /* TCE33024: construction belongs to the host class */
            if (name_eq(d->aliased->methods[mi].name, d->aliased->methods[mi].namelen, "init", 4))
                diag_at(cc, d->aliased->methods[mi].line, d->aliased->methods[mi].col, TC_RULE_IMPL_INIT, "an implementation declares no 'init': construction belongs to the adopting class");
    }
    if (d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_VARIANT) check_variant_shape(cc, d->aliased);
    if (d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_VARIANT)   /* TCE30010: duplicate ctor names */
        for (int i = 0; i < d->aliased->nctors; i++)
            for (int j = i + 1; j < d->aliased->nctors; j++)
                if (name_eq(d->aliased->ctors[i].name, d->aliased->ctors[i].namelen,
                            d->aliased->ctors[j].name, d->aliased->ctors[j].namelen)) {
                    diag_at(cc, d->line, d->col, TC_RULE_VARIANT_DUPLICATE_CONSTRUCTOR, "duplicate variant constructor '%.*s'", d->aliased->ctors[j].namelen, d->aliased->ctors[j].name);
                    break;
                }
    if (d->kind == TC_D_TYPE && d->aliased &&    /* TCE33005: a class attribute needs a type or an initializer */
        (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_IMPL))
        for (int ai = 0; ai < d->aliased->nattrs; ai++)
            if (!d->aliased->attrs[ai].type && !d->aliased->attrs[ai].init)
                diag_at(cc, d->aliased->attrs[ai].line, d->aliased->attrs[ai].col, TC_RULE_CLASS_UNTYPED_FIELD, "class attribute '%.*s' must have a type or an initializer",
                        d->aliased->attrs[ai].namelen, d->aliased->attrs[ai].name ? d->aliased->attrs[ai].name : "");
    if (d->kind == TC_D_TYPE && d->aliased && d->ngenerics > 0 &&   /* TCE33009: static attribute typed with a class template param */
        d->aliased->kind == TC_T_CLASS)
        for (int ai = 0; ai < d->aliased->nattrs; ai++) {
            tc_attr *at = &d->aliased->attrs[ai];
            if (!at->is_static) continue;
            for (int g = 0; g < d->ngenerics; g++)
                if (type_refs_name(at->type, d->generics[g].name, d->generics[g].namelen, 0) ||
                    body_expr_names(at->init, d->generics[g].name, d->generics[g].namelen)) {
                    diag_at(cc, at->line, at->col, TC_RULE_CLASS_STATIC_TYPE_PARAMETER, "static attribute cannot use a class template parameter");
                    break;
                }
        }
    if (d->kind == TC_D_TYPE && d->aliased && d->ngenerics > 0 && d->aliased->kind == TC_T_CLASS)
        for (int sb = 0; sb < d->aliased->n_static_blocks; sb++) {
            tc_stmt *block = d->aliased->static_blocks[sb];
            for (int g = 0; block && g < d->ngenerics; g++)
                if (body_stmt_names(block, d->generics[g].name, d->generics[g].namelen)) {
                    diag_at(cc, block->line, block->col, TC_RULE_CLASS_STATIC_TYPE_PARAMETER, "static block cannot use a class template parameter");
                    break;
                }
        }
    pre_check_impl_method_conflicts(cc, d);
    pre_check_class_contract(cc, d);
}

/* TCE05014: a module declares at most one top-level `fn main`; its shape (spec 2.5.11): a declared result of `int`,
 * `uint` or `void` (TCE05013), no parameters or one `string[]` (TCE05015). */
static int type_is_name(const tc_type *t, const char *nm) {
    return t && t->kind == TC_T_NAME && t->namelen == (int)strlen(nm) && memcmp(t->name, nm, (size_t)t->namelen) == 0;
}
static int is_top_main(const tc_decl *d) {
    return d && d->kind == TC_D_FN && d->namelen == 4 && memcmp(d->name, "main", 4) == 0;
}
static void pre_check_single_main(tc_check *cc, tc_module *m) {
    for (int i = 0; i < m->ndecls; i++) {                     /* TCE05014: at most one top-level `fn main` per file */
        tc_decl *d = m->decls[i];
        if (!is_top_main(d)) continue;
        int earlier = 0;
        for (int j = 0; j < i && !earlier; j++)
            earlier = is_top_main(m->decls[j]) && same_file(m->decls[j]->src_path, d->src_path);
        if (earlier) diag_at(cc, d->line, d->col, TC_RULE_MAIN_DUPLICATE, "duplicate 'main' function");
        if (d->ret && !type_is_name(d->ret, "int") && !type_is_name(d->ret, "uint") && !type_is_name(d->ret, "void"))
            diag_at(cc, d->line, d->col, TC_RULE_MAIN_INVALID_RESULT_TYPE, "'main' returns 'int', 'uint' or 'void'");
        int ok_params = d->nparams == 0 ||
                        (d->nparams == 1 && !d->params[0].rest && d->params[0].type && d->params[0].type->kind == TC_T_ARRAY && type_is_name(d->params[0].type->of, "string"));
        if (!ok_params)
            diag_at(cc, d->line, d->col, TC_RULE_MAIN_INVALID_PARAMETERS, "'main' takes no parameters or one 'string[]'");
    }
}

/* Empty type bodies (TCE05006) and illegal operator overloads (TCE192/193: an operator method must exist on the
 * operator surface and take the arity that operator uses). */
/* One limit on type parameters per declaration (TC_MAX_GENERICS), for a function, a type, its methods,
 * a prototype's methods and the members of a namespace: TCE06011 at the declaration that exceeds it. */
static void generic_count_one(tc_check *cc, uint32_t line, uint32_t col, const char *nm, int nl, int n) {
    if (n > TC_MAX_GENERICS)
        diag_at(cc, line, col, TC_RULE_GENERIC_PARAMETER_LIMIT, "'%.*s' declares %d type parameters: a declaration takes at most %d", nl, nm, n, TC_MAX_GENERICS);
}
static void pre_check_generic_count(tc_check *cc, tc_decl *d) {
    if (!d) return;
    if (d->kind == TC_D_NAMESPACE) { for (int i = 0; i < d->nsubdecls; i++) pre_check_generic_count(cc, d->subdecls[i]); return; }
    if (d->kind == TC_D_FN || d->kind == TC_D_TYPE) generic_count_one(cc, d->line, d->col, d->name, d->namelen, d->ngenerics);
    if (d->kind == TC_D_TYPE && d->aliased)
        for (int k = 0; k < d->aliased->nmethods; k++)
            generic_count_one(cc, d->aliased->methods[k].line, d->aliased->methods[k].col, d->aliased->methods[k].name, d->aliased->methods[k].namelen, d->aliased->methods[k].ngenerics);
    if (d->kind == TC_D_PROTOTYPE)
        for (int k = 0; k < d->nmethods; k++)
            generic_count_one(cc, d->methods[k].line, d->methods[k].col, d->methods[k].name, d->methods[k].namelen, d->methods[k].ngenerics);
}

/* Does the written type `t` name `nm` anywhere: as a name, a generic argument, an element, a member, a field,
 * an attribute, a constructor parameter, a super type or a method signature? */
static int type_names(const tc_type *t, const char *nm, int nl);
static int body_expr_names(const tc_expr *e, const char *nm, int nl);
static int body_stmt_names(const tc_stmt *s, const char *nm, int nl);

static int params_name(const tc_param *ps, int n, const char *nm, int nl) {
    for (int i = 0; i < n; i++) if (type_names(ps[i].type, nm, nl)) return 1;
    return 0;
}

static int method_names(const tc_method *me, const char *nm, int nl) {
    for (int i = 0; i < me->ngenerics; i++) if (type_names(me->generics[i].constraint, nm, nl)) return 1;
    return params_name(me->params, me->nparams, nm, nl) || type_names(me->ret, nm, nl) ||
           body_expr_names(me->body_expr, nm, nl) || body_stmt_names(me->body_block, nm, nl);
}

static int type_names(const tc_type *t, const char *nm, int nl) {
    if (!t) return 0;
    if (t->kind == TC_T_NAME && name_eq(t->name, t->namelen, nm, nl)) return 1;
    if (type_names(t->of, nm, nl) || type_names(t->ret, nm, nl) || type_names(t->enum_as, nm, nl)) return 1;
    for (int i = 0; i < t->nlist; i++)   if (type_names(t->list[i], nm, nl)) return 1;
    for (int i = 0; i < t->ngargs; i++)  if (type_names(t->gargs[i], nm, nl)) return 1;
    if (t->kind == TC_T_STRUCT) for (int i = 0; i < t->nfields; i++) if (type_names(t->fields[i].type, nm, nl)) return 1;
    for (int i = 0; i < t->nattrs; i++)
        if (type_names(t->attrs[i].type, nm, nl) || body_expr_names(t->attrs[i].init, nm, nl)) return 1;
    for (int i = 0; i < t->nsupers; i++) if (type_names(t->supers[i], nm, nl)) return 1;
    for (int i = 0; i < t->nctors; i++)
        for (int j = 0; j < t->ctors[i].nparams; j++) if (type_names(t->ctors[i].params[j].type, nm, nl)) return 1;
    for (int i = 0; i < t->nmethods; i++) if (method_names(&t->methods[i], nm, nl)) return 1;
    for (int i = 0; i < t->n_static_blocks; i++) if (body_stmt_names(t->static_blocks[i], nm, nl)) return 1;
    return 0;
}

static int body_expr_names(const tc_expr *e, const char *nm, int nl) {
    if (!e) return 0;
    if (type_names(e->type, nm, nl) || params_name(e->params, e->nparams, nm, nl)) return 1;
    for (int i = 0; i < e->ntlist; i++) if (type_names(e->tlist[i], nm, nl)) return 1;
    if (body_expr_names(e->a, nm, nl) || body_expr_names(e->b, nm, nl)) return 1;
    if (e->kind != TC_E_ASSIGN && e->kind != TC_E_WHEN && body_expr_names(e->c, nm, nl)) return 1;
    for (int i = 0; i < e->nlist; i++) if (body_expr_names(e->list[i], nm, nl)) return 1;
    for (int i = 0; i < e->ncases; i++)
        if (body_expr_names(e->cases[i].guard, nm, nl) || body_expr_names(e->cases[i].body, nm, nl)) return 1;
    return body_stmt_names(e->block, nm, nl);
}

static int body_stmt_names(const tc_stmt *s, const char *nm, int nl) {
    if (!s) return 0;
    for (int i = 0; i < s->nstmts; i++) if (body_stmt_names(s->stmts[i], nm, nl)) return 1;
    for (int i = 0; i < s->nvars; i++)
        if (type_names(s->vars[i].type, nm, nl) || body_expr_names(s->vars[i].init, nm, nl)) return 1;
    if (type_names(s->var1type, nm, nl)) return 1;
    if (body_expr_names(s->expr, nm, nl) || body_expr_names(s->cond, nm, nl) || body_expr_names(s->update, nm, nl) ||
        body_expr_names(s->iter, nm, nl) || body_expr_names(s->iter_end, nm, nl) || body_expr_names(s->iter_step, nm, nl)) return 1;
    if (body_stmt_names(s->then_s, nm, nl) || body_stmt_names(s->else_s, nm, nl) || body_stmt_names(s->init, nm, nl)) return 1;
    if (s->fndecl) {
        const tc_decl *d = s->fndecl;
        if (params_name(d->params, d->nparams, nm, nl) || type_names(d->ret, nm, nl) ||
            body_expr_names(d->body_expr, nm, nl) || body_stmt_names(d->body_block, nm, nl)) return 1;
    }
    for (int i = 0; i < s->nscases; i++)
        if (body_expr_names(s->scases[i].guard, nm, nl) || body_expr_names(s->scases[i].body_expr, nm, nl) ||
            body_stmt_names(s->scases[i].body_block, nm, nl)) return 1;
    return 0;
}

/* Does the inferred result `ret` (NULL: not inferred) hold the type parameter `nm`? An unknown result counts. */
static int inferred_names(tc_check *cc, tc_sem *ret, const char *nm, int nl) {
    if (!ret) return 0;
    if (ret->kind == TCS_ANY || ret->kind == TCS_ERROR) return 1;
    tc_gbind b = { nm, nl, P(cc, TCS_BOOL) };
    return tc_subst(cc->sem, ret, &b, 1) != ret;
}

/* Every type parameter is used (spec 2.3.4, 2.6.1): a function's in a parameter type or the result type, a
 * type's in its definition. TCE06006 otherwise. */
static void generic_use_one(tc_check *cc, uint32_t line, uint32_t col, const char *nm, int nl, const tc_generic *gs, int ng,
                            const tc_param *ps, int np, const tc_type *ret, tc_sem *inferred, const tc_type *def) {
    for (int g = 0; g < ng; g++) {
        const char *pn = gs[g].name; int pl = gs[g].namelen;
        if (type_names(def, pn, pl) || type_names(ret, pn, pl) || params_name(ps, np, pn, pl) ||
            (!ret && inferred_names(cc, inferred, pn, pl))) continue;
        diag_at(cc, line, col, TC_RULE_GENERIC_UNUSED_PARAMETER, "type parameter '%.*s' of '%.*s' is not used: %s", pl, pn, nl, nm,
                def ? "a type's parameter appears in its definition" : "a function's parameter appears in a parameter type or the result type");
    }
}

static void method_generic_use(tc_check *cc, const tc_method *me) {
    generic_use_one(cc, me->line, me->col, me->name, me->namelen, me->generics, me->ngenerics, me->params, me->nparams,
                    me->ret, (tc_sem *)me->sem_ret, NULL);
}

void check_fn_generic_use(tc_check *cc, tc_decl *d) {
    generic_use_one(cc, d->line, d->col, d->name, d->namelen, d->generics, d->ngenerics, d->params, d->nparams,
                    d->ret, (tc_sem *)d->sem_ret, NULL);
}

/* Logical `&&` and `||` are built in: no operator constraint declares them (spec 2.6.4). */
static void opcons_overloadable(tc_check *cc, uint32_t line, uint32_t col, const tc_opcon *ocs, int n) {
    for (int i = 0; i < n; i++) {
        const tc_expr *x = ocs[i].expr;
        if (x && x->kind == TC_E_BINARY && (x->op == TC_TOK_ANDAND || x->op == TC_TOK_OROR))
            diag_at(cc, line, col, TC_RULE_OPERATOR_NOT_OVERLOADABLE, "operator '%s' is built in and cannot be declared as an operator constraint",
                    x->op == TC_TOK_ANDAND ? "&&" : "||");
    }
}

/* A method's rest group against its context (spec 2.5.2.1): not in `init`, an interface header or an extern. */
static void method_rest_decl(tc_check *cc, const tc_method *me, const char *ctx) {
    const char *forbidden = ctx ? ctx : name_eq(me->name, me->namelen, "init", 4) ? "'init'" : me->is_cfn ? "a coroutine function" : NULL;
    check_rest_decl(cc, me->line, me->col, me->params, me->nparams, me->rest_bad, forbidden);
}

static tc_scope *ns_type_scope(tc_check *cc, tc_scope *outer, tc_decl *ns) {
    tc_scope *s = tc_scope_new(cc->scratch, outer);
    for (int i = 0; i < ns->nsubdecls; i++) {
        tc_decl *sd = ns->subdecls[i];
        if (!sd || sd->kind != TC_D_TYPE || !sd->name) continue;
        int bl; const char *bn = tc_decl_basename(sd, &bl);
        tc_scope_add(s, TC_SYM_TYPE, bn, bl, sd);
    }
    return s;
}

static void pre_check_generic_use(tc_check *cc, tc_scope *outer, tc_decl *d) {
    if (!d) return;
    if (d->kind == TC_D_NAMESPACE) {
        tc_scope *nss = ns_type_scope(cc, outer, d);
        for (int i = 0; i < d->nsubdecls; i++) pre_check_generic_use(cc, nss, d->subdecls[i]);
        return;
    }
    if (d->kind == TC_D_FN) {
        check_fn_generic_use(cc, d); opcons_overloadable(cc, d->line, d->col, d->opcons, d->nopcons);
        check_generic_shadow(cc, outer, d->generics, d->ngenerics, NULL, 0, d->line, d->col);
        check_generic_constraints(cc, d->generics, d->ngenerics, d->line, d->col);
        check_rest_decl(cc, d->line, d->col, d->params, d->nparams, d->rest_bad, d->is_cfn ? "a coroutine function" : NULL);
    }
    if (d->kind == TC_D_TYPE && d->aliased) {
        generic_use_one(cc, d->line, d->col, d->name, d->namelen, d->generics, d->ngenerics, NULL, 0, NULL, NULL, d->aliased);
        opcons_overloadable(cc, d->line, d->col, d->opcons, d->nopcons);
        int own_len; const char *own = tc_decl_basename(d, &own_len);
        check_generic_shadow(cc, outer, d->generics, d->ngenerics, own, own_len, d->line, d->col);
        tc_scope *ts = outer;
        if (d->ngenerics > 0) {
            ts = tc_scope_new(cc->scratch, outer);
            for (int g = 0; g < d->ngenerics; g++) tc_scope_add(ts, TC_SYM_GENERIC, d->generics[g].name, d->generics[g].namelen, NULL);
        }
        for (int k = 0; k < d->aliased->nmethods; k++) {
            const tc_method *me = &d->aliased->methods[k];
            check_generic_shadow(cc, ts, me->generics, me->ngenerics, own, own_len, me->line, me->col);
            method_generic_use(cc, &d->aliased->methods[k]);
            opcons_overloadable(cc, d->aliased->methods[k].line, d->aliased->methods[k].col, d->aliased->methods[k].opcons, d->aliased->methods[k].nopcons);
            method_rest_decl(cc, &d->aliased->methods[k], d->aliased->kind == TC_T_INTERFACE ? "an interface method" : NULL);
        }
    }
    if (d->kind == TC_D_PROTOTYPE) for (int k = 0; k < d->nmethods; k++) {
        check_generic_shadow(cc, outer, d->methods[k].generics, d->methods[k].ngenerics, NULL, 0, d->methods[k].line, d->methods[k].col);
        check_generic_constraints(cc, d->methods[k].generics, d->methods[k].ngenerics, d->methods[k].line, d->methods[k].col);
        method_generic_use(cc, &d->methods[k]);
        opcons_overloadable(cc, d->methods[k].line, d->methods[k].col, d->methods[k].opcons, d->methods[k].nopcons);
        method_rest_decl(cc, &d->methods[k], NULL);
    }
    if (d->kind == TC_D_EXTERN) for (int k = 0; k < d->nmethods; k++) method_rest_decl(cc, &d->methods[k], "an extern function");
}

/* Two declarations of one name where one has a rest group: no overload at all (TCE05034). */
static int rest_overload(tc_check *cc, uint32_t line, uint32_t col, const char *nm, int nl,
                         const tc_param *pa, int na, const tc_param *pb, int nb) {
    int p, k;
    if (!rest_group_of(pa, na, &p, &k) && !rest_group_of(pb, nb, &p, &k)) return 0;
    diag_at(cc, line, col, TC_RULE_FUNCTION_REST_OVERLOAD, "'%.*s' has a rest group: it cannot be overloaded", nl, nm);
    return 1;
}

/* Does the type declaration `d` denote a class or an interface: its own body, or an alias (`type x = Counter`) that
 * resolves, through the module's declarations, to one? */
static int names_class_or_interface(tc_module *m, tc_decl *d, int depth) {
    if (!d || d->kind != TC_D_TYPE || !d->aliased || depth > 8) return 0;
    if (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_INTERFACE) return 1;
    if (d->aliased->kind != TC_T_NAME) return 0;
    for (int own = 1; own >= 0; own--)
        for (int i = 0; i < m->ndecls; i++) {
            tc_decl *o = m->decls[i];
            if (o && o != d && o->kind == TC_D_TYPE && o->name && (!own || o->src_path == d->src_path) &&
                name_eq(o->name, o->namelen, d->aliased->name, d->aliased->namelen))
                return names_class_or_interface(m, o, depth + 1);
        }
    return 0;
}

static void pre_check_type_bodies(tc_check *cc, tc_module *m) {
    for (int i = 0; i < m->ndecls; i++) {                     /* empty type bodies + illegal operator overloads */
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_TYPE || !d->aliased) continue;
        if (d->aliased->kind == TC_T_STRUCT && d->aliased->nfields == 0)
            diag_at(cc, d->line, d->col, TC_RULE_STRUCT_EMPTY, "a struct type needs at least one field");
        if (d->aliased->kind == TC_T_ENUM && d->aliased->necases == 0)
            diag_at(cc, d->line, d->col, TC_RULE_ENUM_EMPTY, "an enum needs at least one case");
        if (d->aliased->kind == TC_T_INTERFACE)                /* an interface method is a header */
            for (int k = 0; k < d->aliased->nmethods; k++)
                if (d->aliased->methods[k].body_expr || d->aliased->methods[k].body_block)
                    diag_at(cc, d->aliased->methods[k].line, d->aliased->methods[k].col, TC_RULE_FUNCTION_INTERFACE_DEFAULT,
                            "interface method '%.*s' has a body: an interface declares headers only",
                            d->aliased->methods[k].namelen, d->aliased->methods[k].name);
        for (int k = 0; k < d->aliased->nmethods; k++)        /* a method is never a coroutine function */
            if (d->aliased->methods[k].is_cfn)
                diag_at(cc, d->aliased->methods[k].line, d->aliased->methods[k].col, TC_RULE_CLASS_COROUTINE_METHOD,
                        "method '%.*s' is declared with 'cfn': a method is declared with 'fn', coroutine methods are not supported",
                        d->aliased->methods[k].namelen, d->aliased->methods[k].name);
        {   /* spec 2.3.1: a class, an interface, or an alias naming one, starts with an uppercase letter */
            int bl = 0; const char *bn = tc_decl_basename(d, &bl);
            if (bn && bl > 0 && bn[0] >= 'a' && bn[0] <= 'z' && names_class_or_interface(m, d, 0))
                diag_at(cc, d->line, d->col, TC_RULE_TYPE_LOWERCASE_NAME, "'%.*s' names a class or an interface: the name starts with an uppercase letter", bl, bn);
        }
    }
}

/* Spec 2.2.3, 2.3.1, 3.8: the names one scope declares are unique, except functions that overload each
 * other. A scope is a file's top level or one namespace; a `let` contributes each name it binds. */
typedef struct { const char *name; int len; uint32_t line, col; const char *src; int is_fn; } scope_name;

static void scope_name_add(scope_name **ns, int *n, int *cap, const char *name, int len, uint32_t line, uint32_t col,
                           const char *src, int is_fn) {
    if (!name || len <= 0 || (len == 1 && name[0] == '_')) return;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *ns = realloc(*ns, sizeof **ns * (size_t)*cap); if (!*ns) abort(); }
    scope_name *e = &(*ns)[(*n)++];
    e->name = name; e->len = len; e->line = line; e->col = col; e->src = src; e->is_fn = is_fn;
}

static void scope_names_of(tc_decl **decls, int n, int top, scope_name **ns, int *nn, int *cap) {
    for (int i = 0; i < n; i++) {
        tc_decl *d = decls[i];
        if (!d) continue;
        if (top && d->parent_ns) continue;              /* a type hoisted out of a namespace belongs to the namespace */
        const char *src = top ? d->src_path : NULL;     /* a file's top level is a scope per file; a namespace is one scope */
        switch (d->kind) {
            case TC_D_TYPE: { int bl; const char *bn = tc_decl_basename(d, &bl); scope_name_add(ns, nn, cap, bn, bl, d->line, d->col, src, 0); break; }
            case TC_D_FN:        scope_name_add(ns, nn, cap, d->name, d->namelen, d->line, d->col, src, 1); break;
            case TC_D_NAMESPACE:
            case TC_D_EXTERN:    scope_name_add(ns, nn, cap, d->name, d->namelen, d->line, d->col, src, 0); break;
            case TC_D_LET:
                for (int v = 0; v < d->nvars; v++) {
                    tc_vardecl *x = &d->vars[v];
                    if (x->dkind) for (int e = 0; e < x->ndelems; e++) scope_name_add(ns, nn, cap, x->delems[e], x->delemlens[e], d->line, d->col, src, 0);
                    else scope_name_add(ns, nn, cap, x->name, x->namelen, d->line, d->col, src, 0);
                }
                break;
            default: break;
        }
    }
}

static void scope_names_report(tc_check *cc, scope_name *ns, int n) {
    for (int i = 0; i < n; i++)
        for (int j = 0; j < i; j++) {
            if (ns[i].src != ns[j].src || !name_eq(ns[i].name, ns[i].len, ns[j].name, ns[j].len)) continue;
            if (ns[i].is_fn && ns[j].is_fn) continue;   /* overloads: the signature scan decides */
            diag_at(cc, ns[i].line, ns[i].col, TC_RULE_DECL_DUPLICATE_NAME, "duplicate declaration '%.*s'", ns[i].len, ns[i].name);
            break;
        }
}

static void check_fn_overload_dups(tc_check *cc, tc_decl **decls, int n, tc_scope *g);

static void pre_check_namespace_names(tc_check *cc, tc_decl *nsd, scope_name **ns, int *cap) {
    int nn = 0;
    scope_names_of(nsd->subdecls, nsd->nsubdecls, 0, ns, &nn, cap);
    scope_names_report(cc, *ns, nn);
    tc_scope *home = tc_scope_decl_home(cc->scratch, cc->global_scope ? cc->global_scope : cc->scope, cc->scope, nsd->nsubdecls ? nsd->subdecls[0] : NULL);
    if (home) check_fn_overload_dups(cc, nsd->subdecls, nsd->nsubdecls, home);
    for (int i = 0; i < nsd->nsubdecls; i++)
        if (nsd->subdecls[i] && nsd->subdecls[i]->kind == TC_D_NAMESPACE) pre_check_namespace_names(cc, nsd->subdecls[i], ns, cap);
}

static void pre_check_scope_names(tc_check *cc, tc_module *m) {
    scope_name *ns = NULL; int nn = 0, cap = 0;
    scope_names_of(m->decls, m->ndecls, 1, &ns, &nn, &cap);
    scope_names_report(cc, ns, nn);
    const char *pre_src = tc_scope_cur_src();
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_NAMESPACE) continue;
        enter_decl_src(cc, d);
        pre_check_namespace_names(cc, d, &ns, &cap);
    }
    leave_decl_src(cc, pre_src);
    free(ns);
}

/* Is `name` declared at top level by the module whose interned path is `from_src`?
 *
 * `from_src` NULL means "anywhere in the program": the import is bound to no module (a check run
 * without the program loader). An import the loader reported never reaches here.
 *
 * The merged namespace makes this a scan: every module's decls are in one list, each tagged with
 * the file it came from. */
static int module_declares(tc_module *m, const char *from_src, const char *name, int namelen) {
    int local_only = 0;                               /* 2: the name exists there but every match is `local` */
    for (int j = 0; j < m->ndecls; j++) {
        tc_decl *t = m->decls[j];
        if (!t) continue;
        if (from_src && t->src_path != from_src) continue;
        if (t->name && t->namelen == namelen && memcmp(t->name, name, (size_t)namelen) == 0 &&
            (t->kind == TC_D_TYPE || t->kind == TC_D_FN || t->kind == TC_D_EXTERN ||
             t->kind == TC_D_NAMESPACE)) {
            if (!t->is_local) return 1;
            local_only = 2;
        }
        if (t->kind == TC_D_LET) {                    /* a global `let` carries its name on the vardecl */
            for (int vj = 0; vj < t->nvars; vj++) {
                tc_vardecl *v = &t->vars[vj];
                int hit = v->name && v->namelen == namelen && memcmp(v->name, name, (size_t)namelen) == 0;
                for (int de = 0; !hit && v->dkind && de < v->ndelems; de++)
                    hit = v->delemlens[de] == namelen && memcmp(v->delems[de], name, (size_t)namelen) == 0;
                if (!hit) continue;
                if (!v->is_local) return 1;
                local_only = 2;
            }
        }
    }
    return local_only;
}

/* A module's top level declaring a name it also imports: the import and the declaration are both reported. */
static int report_shadowed_import(tc_check *cc, tc_module *m, tc_decl *imp, const char *bn, int bnl) {
    int found = 0;
    for (int j = 0; j < m->ndecls; j++) {
        tc_decl *t = m->decls[j];
        if (!t || t->src_path != imp->src_path) continue;
        if (t->name && name_eq(t->name, t->namelen, bn, bnl) &&
            (t->kind == TC_D_TYPE || t->kind == TC_D_FN || t->kind == TC_D_EXTERN || t->kind == TC_D_NAMESPACE)) {
            diag_at(cc, t->line, t->col, TC_RULE_IMPORT_SHADOWED, "'%.*s' is declared here and imported", bnl, bn);
            found = 1;
        }
        if (t->kind != TC_D_LET) continue;
        for (int v = 0; v < t->nvars; v++) {
            tc_vardecl *x = &t->vars[v];
            int hit = x->name && name_eq(x->name, x->namelen, bn, bnl);
            for (int de = 0; !hit && x->dkind && de < x->ndelems; de++) hit = name_eq(x->delems[de], x->delemlens[de], bn, bnl);
            if (!hit) continue;
            diag_at(cc, t->line, t->col, TC_RULE_IMPORT_SHADOWED, "'%.*s' is declared here and imported", bnl, bn);
            found = 1;
        }
    }
    if (found) diag_at(cc, imp->line, imp->col, TC_RULE_IMPORT_SHADOWED, "'%.*s' is imported and declared in this module", bnl, bn);
    return found;
}

/* Does the dotted import item `it` name an exported nested namespace of the module at `from_src`?
 * 1 yes, 2 it does but the namespace (or one on its path) is `local`, 0 no. */
static int module_declares_path(tc_module *m, const char *from_src, const tc_import_item *it, const char **stop, int *stoplen) {
    tc_decl *nsd = tc_import_path_namespace(m, from_src, it, stop, stoplen);
    if (!nsd) return 0;
    for (const tc_decl *q = nsd; q; q = q->parent_ns) if (q->is_local) return 2;
    return 1;
}

/* Does a `*` import of the module at `from_src` export a name that `other_src`'s module also exports,
 * or one of the names `named` binds? The first such name is written to `*hit`. */
static int star_import_clash(tc_module *m, const char *from_src, const char *other_src, const tc_decl *named,
                             const char **hit, int *hitlen) {
    for (int j = 0; j < m->ndecls; j++) {
        tc_decl *t = m->decls[j];
        if (!t || t->src_path != from_src || t->is_local || t->parent_ns) continue;
        const char *names[64]; int lens[64], n = 0;
        if (t->name && (t->kind == TC_D_TYPE || t->kind == TC_D_FN || t->kind == TC_D_EXTERN || t->kind == TC_D_NAMESPACE))
            { names[n] = t->name; lens[n] = t->namelen; n++; }
        else if (t->kind == TC_D_LET)
            for (int vj = 0; vj < t->nvars; vj++) {
                tc_vardecl *v = &t->vars[vj];
                if (v->is_local) continue;
                if (v->name && n < 64) { names[n] = v->name; lens[n] = v->namelen; n++; }
                for (int de = 0; v->dkind && de < v->ndelems && n < 64; de++)
                    if (!(v->delemlens[de] == 1 && v->delems[de][0] == '_')) { names[n] = v->delems[de]; lens[n] = v->delemlens[de]; n++; }
            }
        for (int k = 0; k < n; k++) {
            int clash = 0;
            if (named)
                for (int q = 0; q < named->nimports && !clash; q++) {
                    const tc_import_item *it = &named->imports[q];
                    const char *bn = it->alias ? it->alias : it->name;
                    int bnl = it->alias ? it->aliaslen : it->namelen;
                    clash = name_eq(bn, bnl, names[k], lens[k]);
                }
            else clash = module_declares(m, other_src, names[k], lens[k]) == 1;
            if (clash) { *hit = names[k]; *hitlen = lens[k]; return 1; }
        }
    }
    return 0;
}

/* Import-name checks: import.self, import.unknown-name, import.local-name, import.duplicate-name
 * (named and `*` alike) and import.shadowed. */
static void pre_check_import_names(tc_check *cc, tc_module *m) {
    const char *pre_src = tc_scope_cur_src();
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_IMPORT || d->import_implicit) continue;
        enter_decl_src(cc, d);                                /* the diagnostics name the importing file, not the root's */
        if (d->import_src && d->import_src == d->src_path) {
            diag_at(cc, d->line, d->col, TC_RULE_IMPORT_SELF, "a module does not import from itself");
            continue;
        }
        int resolved = d->import_src && !d->import_failed;
        if (d->import_all && resolved) {                      /* every exported name against the earlier imports of this file */
            for (int j = 0; j < i; j++) {
                tc_decl *e2 = m->decls[j];
                if (!e2 || e2->kind != TC_D_IMPORT || e2->src_path != d->src_path || e2->import_implicit) continue;
                if (e2->import_all && (!e2->import_src || e2->import_failed || e2->import_src == d->import_src)) continue;
                const char *hit; int hitlen;
                if (star_import_clash(m, d->import_src, e2->import_src, e2->import_all ? NULL : e2, &hit, &hitlen))
                    { diag_at(cc, d->line, d->col, TC_RULE_IMPORT_DUPLICATE_NAME, "two imports bind the same name '%.*s'", hitlen, hit); d->import_refused = 1; }
            }
        }
        for (int k = 0; k < d->nimports; k++) {
            tc_import_item *it = &d->imports[k];
            const char *bn = it->alias ? it->alias : it->name;
            int bnl = it->alias ? it->aliaslen : it->namelen;
            /* The imported name does not exist. Without this the binding silently became
             * `any`, type-checked everywhere, and only died in codegen as a generic TCE900 "no
             * lowering target" pointing at the CALL rather than at the typo in the import. */
            const char *stop = it->path; int stoplen = it->pathlen;
            int declared = d->import_failed ? 1 :            /* the loader already reported the import */
                           it->pathlen != it->namelen ? module_declares_path(m, d->import_src, it, &stop, &stoplen) :
                           module_declares(m, d->import_src, it->name, it->namelen);
            if (declared != 1) atomic_store_explicit(&it->used, 1, memory_order_relaxed);   /* reported here: not unused as well */
            if (declared == 2) {                              /* import.local-name: it exists, but only inside its module */
                diag_at(cc, d->line, d->col, TC_RULE_IMPORT_LOCAL_NAME, "'%.*s' is declared local in '%.*s'",
                        it->pathlen, it->path, d->import_pathlen, d->import_path);
            } else if (!declared && it->pathlen != it->namelen) {
                diag_at(cc, d->line, d->col, TC_RULE_IMPORT_UNKNOWN_NAME, "'%.*s' is not a namespace of '%.*s': only a namespace is reached through a path",
                        stoplen, stop, d->import_pathlen, d->import_path);
            } else if (!declared) {
                if (d->import_pathlen > 0)
                    diag_at(cc, d->line, d->col, TC_RULE_IMPORT_UNKNOWN_NAME, "'%.*s' is not declared by '%.*s'",
                            it->namelen, it->name, d->import_pathlen, d->import_path);
                else
                    diag_at(cc, d->line, d->col, TC_RULE_IMPORT_UNKNOWN_NAME, "'%.*s' is not declared by the imported module",
                            it->namelen, it->name);
            }
            for (int j = 0; j <= i; j++) {                    /* an earlier import IN THIS FILE already binds this final name */
                tc_decl *e2 = m->decls[j];
                if (!e2 || e2->kind != TC_D_IMPORT || e2->src_path != d->src_path || e2->import_implicit) continue;
                if (e2->import_all) {
                    if (j < i && e2->import_src && !e2->import_failed && module_declares(m, e2->import_src, bn, bnl) == 1)
                        { diag_at(cc, d->line, d->col, TC_RULE_IMPORT_DUPLICATE_NAME, "two imports bind the same name '%.*s'", bnl, bn); d->import_refused = 1; }
                    continue;
                }
                for (int q = 0; q < e2->nimports; q++) {
                    if (j == i && q >= k) break;
                    const char *on = e2->imports[q].alias ? e2->imports[q].alias : e2->imports[q].name;
                    int onl = e2->imports[q].alias ? e2->imports[q].aliaslen : e2->imports[q].namelen;
                    if (name_eq(on, onl, bn, bnl))
                        { diag_at(cc, d->line, d->col, TC_RULE_IMPORT_DUPLICATE_NAME, "two imports bind the same name '%.*s'", bnl, bn); d->import_refused = 1; }
                }
            }
            if (report_shadowed_import(cc, m, d, bn, bnl)) atomic_store_explicit(&it->used, 1, memory_order_relaxed);
        }
    }
    leave_decl_src(cc, pre_src);
}

/* import.unused: a name no lookup resolved through its import, or a `*` import none of whose names was
 * used. Only imports the loader bound are judged. */
void check_unused_imports(tc_check *cc, tc_module *m) {
    const char *pre_src = tc_scope_cur_src();
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_IMPORT || d->import_implicit || d->import_failed || d->import_refused || !d->import_src || d->import_src == d->src_path) continue;
        enter_decl_src(cc, d);
        if (d->import_all) {
            if (!atomic_load_explicit(&d->import_all_used, memory_order_relaxed))
                diag_at(cc, d->line, d->col, TC_RULE_IMPORT_UNUSED, "nothing imported from '%.*s' is used", d->import_pathlen, d->import_path);
            continue;
        }
        for (int k = 0; k < d->nimports; k++)
            if (!atomic_load_explicit(&d->imports[k].used, memory_order_relaxed))
                diag_at(cc, d->line, d->col, TC_RULE_IMPORT_UNUSED, "'%.*s' is imported but never used", d->imports[k].pathlen, d->imports[k].path);
    }
    leave_decl_src(cc, pre_src);
}

/* Two parameter lists of one length, as a call sees them: 0 distinct, 1 the same types, 2 no call
 * can tell them apart (the same types once a top-level const is dropped, or only `mut` differs). */
int params_overlap(tc_check *cc, tc_scope *g, tc_param *a, tc_param *b, int n) {
    int ambiguous = 0;
    for (int p = 0; p < n; p++) {
        tc_sem *pa = a[p].type ? tc_lower_type_scoped(cc->sem, g, a[p].type) : NULL;
        tc_sem *pb = b[p].type ? tc_lower_type_scoped(cc->sem, g, b[p].type) : NULL;
        if (pa != pb && !same_type_ctx(cc, pa, pb)) {
            if (!pa || !pb || !same_type_ctx(cc, tc_sem_unqual(cc->sem, pa), tc_sem_unqual(cc->sem, pb))) return 0;
            ambiguous = 1;
        }
        if ((a[p].is_mut != 0) != (b[p].is_mut != 0)) ambiguous = 1;
    }
    return ambiguous ? 2 : 1;
}

/* Duplicate free-function overload. Catalog code is TCE05001; this used to emit TCE05005,
 * which the catalog reserves for GENERIC_*_CANNOT_OVERLOAD. This
 * decl-level scan is NOT redundant with the symbol-table pass below — it catches cases
 * that one misses — so it is renumbered, not removed, and dedup'd via dup_reported. */
static void check_fn_overload_dups(tc_check *cc, tc_decl **decls, int n, tc_scope *g) {
    for (int i = 0; i < n; i++) {
        tc_decl *d = decls[i];
        if (!d || d->kind != TC_D_FN || !d->name) continue;
        for (int j = 0; j < i; j++) {
            tc_decl *e = decls[j];
            if (!e || e->kind != TC_D_FN || !e->name || !name_eq(e->name, e->namelen, d->name, d->namelen)) continue;
            /* Only decls from the SAME module can overload each other. In a multi-module build
             * `m->decls` holds the imported modules' declarations too, so this scan was pairing
             * a program's `absF` against the one in `std.math` — which the program had not even
             * imported (`from std.math import exp`) — and reporting TCE05001 on correct code the
             * reference accepts. Cross-module name collisions are governed by imports and
             * visibility, not by overload rules. (stress: phys_026_half_life_ladder) */
            if (!same_file(e->src_path, d->src_path)) continue;
            if (rest_overload(cc, d->line, d->col, d->name, d->namelen, d->params, d->nparams, e->params, e->nparams)) { d->dup_reported = 1; break; }
            /* A GENERIC function cannot be overloaded at all — any same-name pair is
             * TCE05005, whatever the signatures. Only the non-generic case is TCE05001. */
            if (d->ngenerics > 0 || e->ngenerics > 0) {
                d->dup_reported = 1;
                diag_at(cc, d->line, d->col, TC_RULE_FUNCTION_GENERIC_OVERLOAD, "generic function '%.*s' cannot be overloaded", d->namelen, d->name);
                break;
            }
            if (e->nparams != d->nparams) continue;
            int ov = params_overlap(cc, g, d->params, e->params, d->nparams);
            if (ov == 1) { d->dup_reported = 1;   /* a second `main` is main.duplicate alone */
                           if (!name_eq(d->name, d->namelen, "main", 4)) diag_at(cc, d->line, d->col, TC_RULE_FUNCTION_DUPLICATE_OVERLOAD, "duplicate function overload '%.*s'", d->namelen, d->name);
                           break; }
            if (ov == 2) { d->dup_reported = 1;
                           diag_at(cc, d->line, d->col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD, "ambiguous function overload '%.*s': it differs from another only in 'mut' or a top-level 'const'", d->namelen, d->name); break; }
        }
    }
}

/* Prototype declarations inside a namespace: duplicates of one another, and TCE08004 (two methods of one name
 * in a single prototype, overloads included). */
static void pre_check_prototype_dups(tc_check *cc, tc_module *m) {
    for (int i = 0; i < m->ndecls; i++) {                     /* duplicate prototypes inside a namespace */
        tc_decl *ns = m->decls[i];
        if (!ns || ns->kind != TC_D_NAMESPACE) continue;
        for (int a = 0; a < ns->nsubdecls; a++) {
            tc_decl *d = ns->subdecls[a];
            if (!d || d->kind != TC_D_PROTOTYPE || !d->name) continue;
            for (int b = 0; b < a; b++) {
                tc_decl *o = ns->subdecls[b];
                if (o && o->kind == TC_D_PROTOTYPE && o->name && name_eq(o->name, o->namelen, d->name, d->namelen))
                    { diag_at(cc, d->line, d->col, TC_RULE_PROTOTYPE_DUPLICATE, "duplicate prototype for struct '%.*s'", d->namelen, d->name); break; }
            }
        }
    }
    for (int i = 0; i < m->ndecls; i++) {   /* TCE08004: two methods of one name in a prototype, whatever their
                                            * parameter lists (`-()` next to `-(o: V)` included) */
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_PROTOTYPE) continue;
        for (int k = 0; k < d->nmethods; k++)
            for (int q = 0; q < k; q++)
                if (tc_method_names_overlap(&d->methods[q], &d->methods[k])) {
                    diag_at(cc, d->methods[k].line, d->methods[k].col, TC_RULE_PROTOTYPE_DUPLICATE_METHOD,
                            "duplicate method '%.*s' in prototype for '%.*s'",
                            d->methods[k].namelen, d->methods[k].name, d->namelen, d->name);
                    break;
                }
    }
}

/* Bind the module scope's TYPES: every function symbol gets its signature, namespaces are forced to bind theirs
 * too, top-level variables get their declared/inferred type, and the results are recorded for @Type. TCE05001
 * (a duplicate overload) is decided here, once the signatures exist. */
static void pre_bind_global_types(tc_check *cc, tc_module *m, tc_scope *g) {
    for (int i = 0; i < g->nsyms; i++)                        /* bind fn signature types */
        if (g->syms[i].kind == TC_SYM_FN && g->syms[i].decl)
            g->syms[i].type = fn_sig(cc, g->syms[i].decl);
    for (int i = 0; i < m->ndecls; i++)                       /* force namespace fn sigs and const types at
                                                               * EVERY depth (MT: the parallel body phase only
                                                               * reads them; each level's scope chains to its
                                                               * parent's so inferred returns see outer members) */
        if (m->decls[i] && m->decls[i]->kind == TC_D_NAMESPACE)
            force_namespace_memos(cc, g, m->decls[i]);
    for (int i = 0; i < m->ndecls; i++) {                     /* record fn types w/ named-param display */
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_FN || !d->name) continue;
        tc_sem *sig = fn_sig(cc, d);
        tc_typerec *rr = record_type(cc, d->name, d->namelen, d->line, sig);
        if (rr) rr->display = format_fn_display(cc, d, sig);
    }
    for (int i = 0; i < g->nsyms; i++) {                      /* TCE05001: duplicate overloads */
        tc_sym *y = &g->syms[i];
        if (y->kind != TC_SYM_FN || y->noverloads < 2) continue;
        for (int o = 1; o < y->noverloads; o++) {
            tc_sem *fo = fn_sig(cc, y->overloads[o]);
            for (int q = 0; q < o; q++) {
                tc_sem *fq = fn_sig(cc, y->overloads[q]);
                /* Same-module only — see the decl scan above. The overload SET is built from
                 * every module in a multi-module build, so without this a program's own `absF`
                 * collides with `std.math`'s even when only `exp` was imported from it. */
                if (!same_file(y->overloads[o]->src_path, y->overloads[q]->src_path)) continue;   /* (overload sets are per file already) */
                if (fo->nmembers != fq->nmembers) continue;
                int same = 1;
                for (int k = 0; k < fo->nmembers; k++) if (!same_type_ctx(cc, fo->members[k], fq->members[k])) { same = 0; break; }
                if (same) { if (!y->overloads[o]->dup_reported)   /* already reported by the decl scan */
                                diag_at(cc, y->overloads[o]->line, y->overloads[o]->col, TC_RULE_FUNCTION_DUPLICATE_OVERLOAD, "Duplicate function overload");
                            break; }
            }
        }
    }
    for (int i = 0; i < g->nsyms; i++)                        /* bind top-level var types — plain globals and
                                                               * import aliases alike, each through ITS variable */
        if (g->syms[i].kind == TC_SYM_VAR && g->syms[i].var) bind_global_var(cc, g, &g->syms[i], g->syms[i].var);
    for (int i = 0; i < m->ndecls; i++) {                     /* record their types for @Type (as each decl's file sees the name) */
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_LET) continue;
        const char *psrc = enter_decl_src(cc, d);
        for (int j = 0; j < d->nvars; j++) {
            tc_vardecl *v = &d->vars[j];
            for (int e = 0; v->dkind && e < v->ndelems; e++)
                if (v->dvars[e].name && v->dvars[e].dsem)
                    record_type(cc, v->dvars[e].name, v->dvars[e].namelen, v->delemlines[e], (tc_sem *)v->dvars[e].dsem);
            if (v->dkind || !v->name) continue;
            tc_sym *y = tc_scope_lookup_local(g, v->name, v->namelen);
            if (!y || !y->type) continue;
            tc_typerec *rr = record_type(cc, v->name, v->namelen, d->line, (tc_sem *)y->type);
            if (rr && !v->type) {                             /* inferred: reconstruct coroutine / generic-fn-inst display */
                if (v->init && v->init->kind == TC_E_COROUTINE) { const char *cd = build_coroutine_display(cc, v->init); if (cd) rr->display = cd; }
                else { const char *gf = generic_fn_inst_display(cc, v->init); if (gf) rr->display = gf; }
            }
        }
        leave_decl_src(cc, psrc);
    }
}

/* TCE05004: two top-level overloads that DEFAULT parameters make ambiguous at some arity. */
static void pre_check_default_ambiguity(tc_check *cc, tc_module *m, tc_scope *g) {
    for (int i = 0; i < m->ndecls; i++) {                     /* TCE05004: top-level overloads made ambiguous by defaults */
        tc_decl *a = m->decls[i];
        if (!a || a->kind != TC_D_FN || !a->name) continue;
        for (int j = i + 1; j < m->ndecls; j++) {
            tc_decl *b = m->decls[j];
            if (!b || b->kind != TC_D_FN || !b->name) continue;
            if (a->src_path != b->src_path || !name_eq(a->name, a->namelen, b->name, b->namelen)) continue;
            tc_decl *X = a->nparams <= b->nparams ? a : b, *Y = a->nparams <= b->nparams ? b : a;
            if (X->nparams >= Y->nparams) continue;           /* need a strict prefix to be ambiguous via defaults */
            int prefix = 1;
            for (int p = 0; p < X->nparams; p++) {            /* X's params match Y's leading params (by type) */
                tc_sem *xt = X->params[p].type ? tc_lower_type_scoped(cc->sem, g, X->params[p].type) : P(cc, TCS_ANY);
                tc_sem *yt = Y->params[p].type ? tc_lower_type_scoped(cc->sem, g, Y->params[p].type) : P(cc, TCS_ANY);
                if (xt != yt) { prefix = 0; break; }
            }
            int all_def = 1;
            for (int p = X->nparams; p < Y->nparams; p++) if (!Y->params[p].def) { all_def = 0; break; }
            if (prefix && all_def)                            /* a call with X->nparams args matches both → ambiguous */
                diag_at(cc, Y->line, Y->col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD, "ambiguous function overload '%.*s'", Y->namelen, Y->name);
        }
    }
}

/* Every method requirement a type carries: an interface's own headers and, through its supers, the inherited
 * ones; a join's, from each member. Signatures take the instantiation's type arguments. */
typedef struct { tc_method *me; tc_decl *owner; tc_sem *sig; } iface_req;

static void collect_iface_reqs(tc_check *cc, tc_sem *t, iface_req *out, int *n, int cap, int depth) {
    if (!t || depth > 8) return;
    if (t->kind == TCS_JOIN) {
        for (int i = 0; i < t->nmembers; i++) collect_iface_reqs(cc, t->members[i], out, n, cap, depth + 1);
        return;
    }
    if (t->kind != TCS_NOMINAL) return;
    tc_decl *d = (tc_decl *)t->decl;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_INTERFACE) return;
    tc_binds b; tc_binds_of_v(&b, d, t);
    for (int i = 0; i < d->aliased->nmethods && *n < cap; i++) {
        tc_method *me = &d->aliased->methods[i];
        tc_sem *sig = method_signature(cc, d, me);
        if (!sig || sig->kind != TCS_FUNCTION) continue;
        if (b.n) sig = tc_subst(cc->sem, sig, b.p, b.n);
        out[*n].me = me; out[*n].owner = d; out[*n].sig = sig; (*n)++;
    }
    for (int i = 0; i < d->aliased->nsupers; i++) {
        tc_sem *s = lower_decl_type(cc, d, d->aliased->supers[i]);
        if (s && b.n) s = tc_subst(cc->sem, s, b.p, b.n);
        collect_iface_reqs(cc, s, out, n, cap, depth + 1);
    }
    tc_binds_free(&b);
}

/* Spec 3.1.16 and 3.1.26: requirements of one name and one parameter list, contributed by different
 * interfaces, combine only when identical; a different result, parameter mutability or purity is a conflict
 * (TCE30001). A requirement declared by `self` is reported at its own line, the others at (line, col). */
static void check_combined_reqs(tc_check *cc, tc_sem *t, tc_decl *self, uint32_t line, uint32_t col) {
    enum { CAP = 256 };
    iface_req reqs[CAP]; int n = 0;
    collect_iface_reqs(cc, t, reqs, &n, CAP, 0);
    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n; j++) {
            iface_req *a = &reqs[i], *b = &reqs[j];
            if (a->owner == b->owner || !tc_method_names_overlap(a->me, b->me) || a->sig->nmembers != b->sig->nmembers) continue;
            int same = 1;
            for (int p = 0; p < a->sig->nmembers && same; p++)
                same = tc_sem_prove(cc->sem, a->sig->members[p], b->sig->members[p], TC_REL_IDENTITY, NULL);
            if (!same) continue;
            const char *why = NULL;
            if (!tc_sem_prove(cc->sem, a->sig->elem, b->sig->elem, TC_REL_IDENTITY, NULL)) why = "result types";
            for (int p = 0; !why && p < a->sig->nmembers; p++)
                if (tc_sem_permissions(a->sig, p) != tc_sem_permissions(b->sig, p)) why = "parameter permissions";
            if (!why && tc_sem_returns_new(a->sig) != tc_sem_returns_new(b->sig)) why = "result freshness";
            if (!why && a->me->flows_self != b->me->flows_self) why = "receiver flow permissions";
            if (!why && (a->me->is_pure != 0) != (b->me->is_pure != 0)) why = "receiver mutability";
            if (!why) continue;
            tc_method *own = a->owner == self ? a->me : b->owner == self ? b->me : NULL;
            diag_at(cc, own ? own->line : line, own ? own->col : col, TC_RULE_TYPE_MISMATCH,
                    "method '%.*s' of '%.*s' and '%.*s' of '%.*s' combine with different %s: one requirement cannot have both",
                    a->me->namelen, a->me->name, a->owner->namelen, a->owner->name,
                    b->me->namelen, b->me->name, b->owner->namelen, b->owner->name, why);
        }
}

/* Duplicate methods inside one type body, and against the bodies it inherits from (TCE33006/TCE062): same name and
 * same signature is a redeclaration; same name and a DIFFERENT signature is a legal overload. */
static void pre_check_type_body_dups(tc_check *cc, tc_module *m, tc_scope *g) {
    for (int i = 0; i < m->ndecls; i++) {                     /* duplicate methods in a type body */
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_TYPE || !d->aliased) continue;
        enter_decl_src(cc, d);                                /* (restored after the pre-pass) */
        tc_type *tb = d->aliased;
        if (tb->kind != TC_T_INTERFACE && tb->kind != TC_T_CLASS && tb->kind != TC_T_IMPL) continue;
        tc_rule dupcode = tb->kind == TC_T_INTERFACE ? TC_RULE_TCE062 : (tb->kind == TC_T_IMPL ? TC_RULE_CLASS_DUPLICATE_MEMBER : TC_RULE_CLASS_DUPLICATE_MEMBER);
        /* Where a METHOD-level generic may live. A generic method has no single
         * body — every call is its own instantiation — so it cannot sit in a vtable slot or be
         * inherited as one body:
         *  - an INTERFACE method cannot be generic (the reference's grammar refuses `fn m<T>` there
         *    outright; we parse it and must say so): TCE065.
         *  - an IMPL bundle's method cannot be generic: neither compiler instantiates it (the
         *    reference dies at codegen with "Unresolved function target"): TCE33023, at the source. */
        for (int x = 0; x < tb->nmethods; x++) {
            tc_method *gm = &tb->methods[x];
            if (gm->ngenerics <= 0) continue;
            if (tb->kind == TC_T_INTERFACE)
                diag_at(cc, gm->line, gm->col, TC_RULE_TCE065, "interface method '%.*s' cannot be generic (no single body to dispatch through the interface)", gm->namelen, gm->name);
            else if (tb->kind == TC_T_IMPL)
                diag_at(cc, gm->line, gm->col, TC_RULE_IMPL_GENERIC_METHOD, "impl method '%.*s' cannot be generic (a bundle method is reused as one body)", gm->namelen, gm->name);
        }
        for (int x = 0; x < tb->nmethods; x++)
            for (int y = x + 1; y < tb->nmethods; y++) {
                if (name_eq(tb->methods[x].name, tb->methods[x].namelen, tb->methods[y].name, tb->methods[y].namelen) &&
                    (tb->methods[x].ngenerics > 0 || tb->methods[y].ngenerics > 0)) {   /* generic methods can't be overloaded → TCE05005 */
                    diag_at(cc, tb->methods[y].line, tb->methods[y].col, TC_RULE_FUNCTION_GENERIC_OVERLOAD, "generic method '%.*s' cannot be overloaded", tb->methods[y].namelen, tb->methods[y].name);
                    continue;
                }
                int ov = tc_method_names_overlap(&tb->methods[x], &tb->methods[y]) && tb->methods[x].nparams == tb->methods[y].nparams
                       ? params_overlap(cc, g, tb->methods[x].params, tb->methods[y].params, tb->methods[y].nparams) : 0;
                if (ov == 2) {
                    diag_at(cc, tb->methods[y].line, tb->methods[y].col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD,
                            "ambiguous overload '%.*s': it differs from another only in 'mut' or a top-level 'const'", tb->methods[y].namelen, tb->methods[y].name);
                    continue;
                }
                if (methods_same_sig(cc, g, &tb->methods[x], &tb->methods[y])) {
                    diag_at(cc, tb->methods[y].line, tb->methods[y].col, dupcode,
                            "duplicate method '%.*s'", tb->methods[y].namelen, tb->methods[y].name);
                    continue;
                }
                /* same-named overloads a call reaches both: both take zero arguments (every parameter
                 * defaulted), or one's parameters lead the other's and the rest are defaulted → TCE05004 */
                if (tc_method_names_overlap(&tb->methods[x], &tb->methods[y])) {
                    tc_method *X = tb->methods[x].nparams <= tb->methods[y].nparams ? &tb->methods[x] : &tb->methods[y];
                    tc_method *Y = X == &tb->methods[x] ? &tb->methods[y] : &tb->methods[x];
                    int dx = 1, dy = 1, prefix = X->nparams < Y->nparams, rest_def = 1;
                    for (int p = 0; p < X->nparams; p++) if (!X->params[p].def) { dx = 0; break; }
                    for (int p = 0; p < Y->nparams; p++) if (!Y->params[p].def) { dy = 0; break; }
                    for (int p = 0; prefix && p < X->nparams; p++) {
                        tc_sem *xt = X->params[p].type ? tc_lower_type_scoped(cc->sem, g, X->params[p].type) : NULL;
                        tc_sem *yt = Y->params[p].type ? tc_lower_type_scoped(cc->sem, g, Y->params[p].type) : NULL;
                        if (xt != yt) prefix = 0;
                    }
                    for (int p = X->nparams; prefix && p < Y->nparams; p++) if (!Y->params[p].def) rest_def = 0;
                    if ((dx && dy) || (prefix && rest_def))
                        diag_at(cc, tb->methods[y].line, tb->methods[y].col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD,
                                "ambiguous overload '%.*s': a call with %d argument(s) fits both", tb->methods[y].namelen, tb->methods[y].name,
                                dx && dy ? 0 : X->nparams);
                }
            }
        if (tb->kind == TC_T_INTERFACE && tb->nsupers > 0 && !iface_cycle(cc, d, d, 0)) {   /* its own and inherited requirements combine → TCE30001 */
            tc_sem *args[TC_MAX_GENERICS]; int ng = d->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : d->ngenerics;
            for (int gi = 0; gi < ng; gi++) args[gi] = tc_sem_named(cc->sem, d->generics[gi].name, d->generics[gi].namelen);
            check_combined_reqs(cc, tc_sem_nominal_g(cc->sem, d, d->name, d->namelen, args, ng), d, d->line, d->col);
        }
    }
}

/* Spec 2.9.13 operator headers, judged on every name of a method in a class, interface or impl body or
 * a struct prototype: `&&`, `||`, `==`, `!=`, `=`, `??` are not overloadable (TCE09052); a binary
 * operator takes one operand, a unary none, `+`/`-` either; ordering comparisons return bool, `#`
 * returns string, `++`/`--` return the declaring type; `[]` takes at least one index, `[-]` one
 * uint, `[]=` indices then the value, `[-]=` a uint then the value, and both writes return void
 * (codegen emits them as void calls); `()` takes any list (TCE09053). The result is the explicit or
 * inferred one, so this runs after the body memos. */
typedef struct { const char *name; int min, max; } tc_op_arity;
static const tc_op_arity k_op_arity[] = {
    { "+", 0, 1 }, { "-", 0, 1 },
    { "*", 1, 1 }, { "/", 1, 1 }, { "%", 1, 1 }, { "&", 1, 1 }, { "|", 1, 1 }, { "^", 1, 1 }, { "<<", 1, 1 }, { ">>", 1, 1 },
    { "<", 1, 1 }, { "<=", 1, 1 }, { ">", 1, 1 }, { ">=", 1, 1 },
    { "!", 0, 0 }, { "~", 0, 0 }, { "++", 0, 0 }, { "--", 0, 0 }, { "#", 0, 0 },
    { "[]", 1, 1 << 20 }, { "[-]", 1, 1 }, { "[]=", 2, 1 << 20 }, { "[-]=", 2, 2 }, { "()", 0, 1 << 20 },
    { NULL, 0, 0 }
};
static const char *k_op_builtin[] = { "&&", "||", "==", "!=", "=", "??", NULL };

static const char *method_names_any(const tc_method *m, const char *const *names) {
    for (int i = 0; names[i]; i++) if (tc_method_answers_to(m, names[i], (int)strlen(names[i]))) return names[i];
    return NULL;
}

static void operator_header_one(tc_check *cc, tc_decl *d, tc_method *wm, tc_scope *g, const char *op, int min, int max) {
    if (wm->nparams < min || wm->nparams > max) {
        if (min == max) diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '%s' takes %d parameter(s), not %d", op, min, wm->nparams);
        else if (max >= (1 << 20)) diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '%s' takes at least %d parameter(s), not %d", op, min, wm->nparams);
        else diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '%s' takes %d or %d parameter(s), not %d", op, min, max, wm->nparams);
        return;
    }
    {   /* defaults: `()` under the ordinary rules, `[]` and `[]=` on an index after the first, never on the value or on a fixed operand */
        int is_call = strcmp(op, "()") == 0, is_get = strcmp(op, "[]") == 0, is_set = strcmp(op, "[]=") == 0;
        for (int p = 0; !is_call && p < wm->nparams; p++) {
            if (!wm->params[p].def) continue;
            if ((is_get || is_set) && p == 0)
                diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "the first index of '%s' takes no default value: at least one index is written", op);
            else if (is_set && p == wm->nparams - 1)
                diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "the value parameter of '[]=' takes no default value: the assigned value supplies it");
            else if (!is_get && !is_set)
                diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '%s' takes no default values: its operands are always written", op);
            else continue;
            break;
        }
    }
    if ((strcmp(op, "[-]") == 0 || strcmp(op, "[-]=") == 0) && wm->nparams >= 1) {
        tc_sem *ps = wm->params[0].type ? tc_lower_type_scoped(cc->sem, g, wm->params[0].type) : NULL;
        if (ps && ps->kind != TCS_UINT && ps->kind != TCS_ERROR)
            diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '%s' takes a uint distance", op);
    }
    int is_write = strcmp(op, "[]=") == 0 || strcmp(op, "[-]=") == 0;
    int is_order = strcmp(op, "<") == 0 || strcmp(op, "<=") == 0 || strcmp(op, ">") == 0 || strcmp(op, ">=") == 0;
    int is_hash = strcmp(op, "#") == 0;
    int is_step = strcmp(op, "++") == 0 || strcmp(op, "--") == 0;
    if (!is_write && !is_order && !is_hash && !is_step) return;
    if (!wm->ret && !wm->body_expr && !wm->body_block) {    /* a bodiless header without a result is void */
        if (!is_write) diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '%s' must declare its result", op);
        return;
    }
    cc->scope = g;
    tc_sem *rs = infer_method_ret(cc, d, wm);
    if (!rs || rs->kind == TCS_ERROR) return;
    tc_decl *od = d->kind == TC_D_PROTOTYPE ? proto_target_decl(cc, d) : d;   /* the operand's declaration: a prototype's is its struct */
    if (rs->kind == TCS_NAMED) {                          /* the declaring type's own parameter is a value; an unresolved name is already reported */
        int own = 0;
        for (int gi = 0; od && gi < od->ngenerics; gi++)
            if (name_eq(od->generics[gi].name, od->generics[gi].namelen, rs->name, rs->namelen)) own = 1;
        if (!own && !(rs->namelen == 4 && memcmp(rs->name, "Self", 4) == 0)) return;
    }
    if (is_write && rs->kind != TCS_VOID)
        diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "index-write operator '%s' returns a value: it must return void", op);
    else if (is_order && rs->kind != TCS_BOOL)
        diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "ordering operator '%s' must return bool", op);
    else if (is_hash && rs->kind != TCS_STRING)
        diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '#' must return string");
    else if (is_step) {                                   /* the operand type: the class with its own parameters, the prototype's struct; in an impl only `Self` */
        int is_self = rs->kind == TCS_NAMED && rs->namelen == 4 && memcmp(rs->name, "Self", 4) == 0;
        int is_own = 0;
        if (d->kind == TC_D_TYPE && rs->kind == TCS_NOMINAL && rs->decl == d && d->aliased && d->aliased->kind != TC_T_IMPL) {
            is_own = rs->nmembers == d->ngenerics;
            for (int gi = 0; is_own && gi < d->ngenerics; gi++)
                is_own = rs->members[gi] && rs->members[gi]->kind == TCS_NAMED &&
                         name_eq(rs->members[gi]->name, rs->members[gi]->namelen, d->generics[gi].name, d->generics[gi].namelen);
        }
        if (d->kind == TC_D_PROTOTYPE && od) {            /* the struct itself, or the generic struct with its own parameters */
            if (rs->kind == TCS_STRUCT) is_own = rs->decl == od;
            else if (rs->kind == TCS_NOMINAL && rs->decl == od) {
                is_own = rs->nmembers == od->ngenerics;
                for (int gi = 0; is_own && gi < od->ngenerics; gi++)
                    is_own = rs->members[gi] && rs->members[gi]->kind == TCS_NAMED &&
                             name_eq(rs->members[gi]->name, rs->members[gi]->namelen, od->generics[gi].name, od->generics[gi].namelen);
            }
        }
        if ((!is_self && !is_own) || tc_sem_is_const(rs))
            diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_INVALID_SIGNATURE, "operator '%s' must return the operand type (%s)", op,
                    d->kind == TC_D_PROTOTYPE ? "the struct" : d->aliased && d->aliased->kind == TC_T_IMPL ? "'Self'" : "the declaring type or 'Self'");
    }
}

static void operator_header(tc_check *cc, tc_decl *d, tc_method *wm, tc_scope *g) {
    const char *builtin = method_names_any(wm, k_op_builtin);
    if (builtin) {
        diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_NOT_OVERLOADABLE, "operator '%s' is built in and cannot be overloaded", builtin);
        return;
    }
    for (int i = 0; k_op_arity[i].name; i++)
        if (tc_method_answers_to(wm, k_op_arity[i].name, (int)strlen(k_op_arity[i].name)))
            operator_header_one(cc, d, wm, g, k_op_arity[i].name, k_op_arity[i].min, k_op_arity[i].max);
    for (int n = -1; n < wm->nalts; n++) {                /* a name that is neither an identifier nor an operator can never be called */
        const char *nm = n < 0 ? wm->name : wm->alts[n].name; int nl = n < 0 ? wm->namelen : wm->alts[n].namelen;
        if (!nm || nl <= 0 || (nm[0] >= 'a' && nm[0] <= 'z') || (nm[0] >= 'A' && nm[0] <= 'Z') || nm[0] == '_') continue;
        int known = 0;
        for (int i = 0; k_op_arity[i].name; i++) if (name_eq(nm, nl, k_op_arity[i].name, (int)strlen(k_op_arity[i].name))) known = 1;
        if (!known) diag_at(cc, wm->line, wm->col, TC_RULE_OPERATOR_NOT_OVERLOADABLE, "'%.*s' is not an overloadable operator", nl, nm);
    }
}

static void pre_check_operator_headers(tc_check *cc, tc_module *m, tc_scope *g) {
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d) continue;
        enter_decl_src(cc, d);                                /* (restored after the pre-pass) */
        if (d->kind == TC_D_TYPE && d->aliased &&
            (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_IMPL || d->aliased->kind == TC_T_INTERFACE))
            for (int k = 0; k < d->aliased->nmethods; k++) operator_header(cc, d, &d->aliased->methods[k], g);
        if (d->kind == TC_D_PROTOTYPE)
            for (int k = 0; k < d->nmethods; k++) operator_header(cc, d, &d->methods[k], g);
    }
}

/* Force every cross-decl memo the body phase may demand, so the parallel bodies only READ shared state:
 * the builtin surfaces, the method-return memos (m->sem_ret) and the inferred attribute types (a->sem_type). */
static void pre_force_body_memos(tc_check *cc, tc_module *m, tc_scope *g) {
    if (!cc->builtins) load_builtins(cc);
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        enter_decl_src(cc, d);                                /* (restored after the pre-pass) */
        if (d && d->kind == TC_D_TYPE && d->aliased &&
            (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_IMPL || d->aliased->kind == TC_T_INTERFACE)) {
            for (int k = 0; k < d->aliased->nattrs; k++) { cc->scope = g; attr_type(cc, d, &d->aliased->attrs[k]); }
            for (int k = 0; k < d->aliased->nmethods; k++) { cc->scope = g; infer_method_ret(cc, d, &d->aliased->methods[k]); }
        }
        if (d && d->kind == TC_D_PROTOTYPE)
            for (int k = 0; k < d->nmethods; k++) { cc->scope = g; infer_method_ret(cc, d, &d->methods[k]); }
    }
}

static void pre_check_opaque_uses(tc_check *cc, tc_module *m) {
    for (int i = 0; i < m->nopaques; i++) {
        tc_type *t = m->opaques[i];
        if (!t->opaque_named)
            diag_at(cc, t->line, t->col, TC_RULE_OPAQUE_ANONYMOUS, "an opaque type must be the whole body of a named type declaration: write 'type Name = opaque' and use the name here");
        if (t->opaque_bad_word)
            diag_at(cc, t->line, t->col, TC_RULE_SYNTAX_INVALID_SOURCE, "a pointer opaque type is written 'opaque<ptr>'");
    }
}

/* Spec 3.1.14: `type Color2 = Color | "purple"` is a string union, not a bound. The alias takes
 * the merged set as its body, so it is a string union of its own name everywhere. */
static void pre_rewrite_string_unions(tc_check *cc, tc_module *m) {
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_UNION || d->ngenerics) continue;
        const char *previous = enter_decl_src(cc, d);
        tc_sem *lowered = tc_lower_type_scoped(cc->sem, decl_home_scope(cc, d), d->aliased);
        leave_decl_src(cc, previous);
        tc_decl *sd = nominal_type_decl(lowered);
        if (!tc_is_strenum_decl(sd)) continue;
        tc_type *body = tc_arena_alloc(cc->sem->arena, sizeof(tc_type));
        *body = *sd->aliased;
        body->line = d->aliased->line; body->col = d->aliased->col;
        d->aliased = body;
    }
}

/* Every declared enum's backing type is settled before anything reads its encoding. */
static void pre_resolve_enum_backing(tc_check *cc, tc_module *m) {
    tc_scope *g = cc->scope;
    const char *pre_src = tc_scope_cur_src();
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_ENUM || !d->aliased->enum_as) continue;
        enter_decl_src(cc, d);
        cc->scope = decl_home_scope(cc, d);
        if (d->ngenerics) {
            cc->scope = tc_scope_new(cc->scratch, cc->scope);
            bind_generics(cc, cc->scope, d->generics, d->ngenerics);
        }
        resolve_enum_backing(cc, d->aliased);
        cc->scope = g;
    }
    leave_decl_src(cc, pre_src);
}

void check_module_pre(tc_check *cc, tc_module *m) {
    cc->module = m;
    pre_resolve_enum_backing(cc, m);
    pre_rewrite_string_unions(cc, m);
    pre_check_opaque_uses(cc, m);
    pre_check_single_main(cc, m);
    pre_check_type_bodies(cc, m);
    pre_check_scope_names(cc, m);
    pre_check_import_names(cc, m);
    check_fn_overload_dups(cc, m->decls, m->ndecls, cc->scope);
    const char *pre_src = tc_scope_cur_src();
    for (int i = 0; i < m->ndecls; i++) {                     /* TCE04001: a top-level variable must be const */
        tc_decl *d = m->decls[i];
        if (!d) continue;
        enter_decl_src(cc, d);                                /* every type name below resolves as d's file sees it (restored after the pre-pass) */
        pre_check_var_decl(cc, m, d);
        pre_check_prototype_decl(cc, m, i, d);
        if (d->kind == TC_D_IMPORT && d->import_pathlen >= 6 &&   /* TCE01007: `…​.index` is implicit */
            memcmp(d->import_path + d->import_pathlen - 6, ".index", 6) == 0)
            diag_at(cc, d->line, d->col, TC_RULE_IMPORT_INDEX_NAMED, "redundant '.index' in import path");
        pre_check_extern_decl(cc, d);
        tc_scope *module_scope = cc->scope;
        if (d->kind == TC_D_TYPE && d->parent_ns) cc->scope = decl_home_scope(cc, d);
        pre_check_type_decl(cc, d);
        cc->scope = module_scope;
        pre_check_generic_count(cc, d);
    }
    tc_scope *g = cc->scope;
    pre_check_prototype_dups(cc, m);
    pre_bind_global_types(cc, m, g);
    pre_check_default_ambiguity(cc, m, g);
    pre_check_type_body_dups(cc, m, g);
    pre_force_body_memos(cc, m, g);
    for (int i = 0; i < m->ndecls; i++) {
        if (!m->decls[i]) continue;
        enter_decl_src(cc, m->decls[i]);
        pre_check_generic_use(cc, g, m->decls[i]);
    }
    pre_check_operator_headers(cc, m, g);
    leave_decl_src(cc, pre_src);                              /* the pre-pass leaves no file preference behind */
    cc->scope = g;
}

/* Body-grade checking for ONE top-level decl — the parallel unit. Everything here
 * only READS shared state (signatures/method returns pre-forced by the serial pre-pass,
 * interning self-locked); scopes/diag buffers come from the per-thread cc. */
/* A child scope of `g` with the decl's generic params registered, so check_type_ann
 * can tell a generic-param reference from a genuinely unknown type name. */
static tc_scope *ann_scope(tc_check *cc, tc_scope *g, tc_decl *d) {
    if (!d->ngenerics) return g;
    tc_scope *as = tc_scope_new(cc->scratch, g);
    bind_generics(cc, as, d->generics, d->ngenerics);
    return as;
}

/* Pre-pass: build every namespace's member scope once, at every depth, so the cross-decl memos it
 * writes (fn `sem_ret`s, const-initializer `e->sem`s) exist before the parallel body phase, which
 * must only READ them. */
static void force_namespace_memos(tc_check *cc, tc_scope *outer, tc_decl *ns) {
    tc_scope *nss = ns_member_scope(cc, outer, ns);
    for (int i = 0; i < ns->nsubdecls; i++)
        if (ns->subdecls[i] && ns->subdecls[i]->kind == TC_D_NAMESPACE) force_namespace_memos(cc, nss, ns->subdecls[i]);
}

/* The annotations of a module-level or namespace `let` pass the checks every annotation does, in cc->scope. */
static void check_global_annotations(tc_check *cc, tc_decl *d) {
    for (int v = 0; v < d->nvars; v++) {
        tc_type *t = d->vars[v].type;
        if (!t || d->vars[v].dkind == '(') continue;
        check_self_misuse(cc, t);
        if (names_tuple(cc, t))
            diag_at(cc, t->line, t->col, TC_RULE_TUPLE_MISPLACED_TYPE, "a tuple is a function's result only: not a variable type");
        check_type_ann(cc, t);
    }
}

/* Check the fn bodies of namespace `d` against its member scope, recursing into nested namespaces
 * (each nested one's scope chains to its parent's, so `Inner`'s fns see `Outer`'s members). */
static void check_namespace_bodies(tc_check *cc, tc_scope *g, tc_decl *d) {
    tc_scope *nss = ns_member_scope(cc, g, d);
    for (int k = 0; k < d->nsubdecls; k++) {
        tc_decl *sd = d->subdecls[k];
        if (!sd) continue;
        if (sd->kind == TC_D_NAMESPACE) { check_namespace_bodies(cc, nss, sd); continue; }
        if (sd->kind == TC_D_LET) { cc->scope = nss; check_global_annotations(cc, sd); cc->scope = g; continue; }
        if (sd->kind != TC_D_FN) continue;
        cc->scope = nss; check_fn(cc, sd, nss);
        cc->scope = ann_scope(cc, nss, sd);
        for (int j = 0; j < sd->nparams; j++) { check_self_misuse(cc, sd->params[j].type);
                                                check_param_type(cc, sd->params[j].type);
                                                check_type_ann(cc, sd->params[j].type); }
        check_self_misuse(cc, sd->ret); check_type_ann(cc, sd->ret);
        cc->scope = g;
    }
}

/* Body-phase checks for the declarations that are not class-like: a free function (its body and
 * parameter / return annotations), a namespace (recursively), and a type alias (TCE30015
 * double-nullable and the annotation walk). */
void check_body_fn_ns_alias(tc_check *cc, tc_module *m, tc_scope *g, int i) {
    tc_decl *d = m->decls[i];
    if (d && d->kind == TC_D_FN) {
        cc->scope = g; check_fn(cc, d, g);
        cc->scope = ann_scope(cc, g, d);            /* the fn's generics, for the unknown-type check */
        for (int j = 0; j < d->nparams; j++) { check_self_misuse(cc, d->params[j].type);  /* Self in free fn */
                                               check_param_type(cc, d->params[j].type);
                                               check_type_ann(cc, d->params[j].type); }    /* TCE03005/142 */
        check_self_misuse(cc, d->ret); check_type_ann(cc, d->ret);
        cc->scope = g;
    }
    if (d && d->kind == TC_D_NAMESPACE) check_namespace_bodies(cc, g, d);   /* namespace fns check against the ns scope (nested too) */
    if (d && d->kind == TC_D_LET) { cc->scope = g; check_global_annotations(cc, d); }
    if (d && d->kind == TC_D_TYPE && d->aliased) {        /* Self in a non-class/iface/impl type */
        int k = d->aliased->kind;
        if (k != TC_T_CLASS && k != TC_T_INTERFACE && k != TC_T_IMPL) check_self_misuse(cc, d->aliased);
        tc_scope *hs = decl_home_scope(cc, d);            /* its own annotations resolve in its home scope */
        check_double_nullable(cc, hs, d->aliased);        /* TCE30015: `type X = T??` */
        cc->scope = ann_scope(cc, hs, d);         /* the alias's generics, for the unknown-type check */
        check_generic_constraints(cc, d->generics, d->ngenerics, d->line, d->col);
        cc->ann_root = d->aliased; check_type_ann(cc, d->aliased); cc->ann_root = NULL;   /* TCE31006 dup struct field, TCE03004/141 */
        cc->scope = g;
    }
}

/* A class satisfies each interface it declares: every interface method must be implemented with a matching
 * signature (TCE30001), reported once per missing/mismatched method. An `impl` is only a partial bundle, so
 * this runs for TC_T_CLASS only. */
static void check_class_satisfies_supers(tc_check *cc, tc_decl *d, tc_type *b, tc_scope *hs) {
    tc_scope *saved_scope = cc->scope;
    hs = ann_scope(cc, hs, d);
    cc->scope = hs;
    if (d->ngenerics < 0 || (size_t)d->ngenerics > SIZE_MAX / sizeof(tc_sem *)) abort();
    tc_sem **args = d->ngenerics ? tc_arena_alloc(cc->scratch, (size_t)d->ngenerics * sizeof(*args)) : NULL;
    for (int i = 0; i < d->ngenerics; i++)
        args[i] = tc_sem_named(cc->sem, d->generics[i].name, d->generics[i].namelen);
    tc_sem *self = tc_sem_nominal_g(cc->sem, d, d->name, d->namelen, args, d->ngenerics);
    for (int k = 0; b->kind == TC_T_CLASS && k < b->nsupers; k++) {   /* a CLASS must satisfy its
                                                       * interfaces; an impl is only a partial bundle */
        tc_sem *s = tc_lower_type_scoped(cc->sem, hs, b->supers[k]);
        if (s->kind != TCS_NOMINAL) continue;
        tc_decl *sd = (tc_decl *)s->decl;
        if (k >= b->nsupers - b->n_impl_supers && sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind != TC_T_IMPL) continue;
        /* A GENERIC class, or a generic interface, or both. This branch used to skip conformance
         * almost entirely — one narrow heuristic (a method returning a primitive where the
         * interface requires a nominal) stood in for the whole check, behind a `TODO(generics)`.
         * It fired on 33 declarations across the corpus, so "generics are involved" was not a
         * corner case: a third of them were never checked, and wrong ARITY and wrong concrete
         * return types both compiled silently.
         *
         * It is checkable now. Bind the INTERFACE's parameters to the arguments the class actually
         * wrote (`class C<T> : I<T>` → U := T) and leave the class's own parameters symbolic, then
         * run the same comparison the non-generic path runs. A symbolic `T` meets a symbolic `T`
         * and matches; a concrete mismatch does not. (tc_satisfies_iface_inst is the machinery
         * for the same question; here it is asked at the declaration.) */
        if (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_IMPL) {
            tc_type *impb = sd->aliased;
            tc_gbind ab[TC_MAX_GENERICS];
            int nab = sd->ngenerics == s->nmembers && sd->ngenerics <= TC_MAX_GENERICS ? sd->ngenerics : 0;
            for (int g = 0; g < nab; g++) { ab[g].name = sd->generics[g].name; ab[g].len = sd->generics[g].namelen; ab[g].type = s->members[g]; }
            for (int q = 0; q < impb->nsupers; q++) {
                tc_sem *qs = lower_decl_type(cc, sd, impb->supers[q]);
                if (qs && nab > 0) qs = tc_subst(cc->sem, qs, ab, nab);
                tc_decl *qd = qs && qs->kind == TCS_NOMINAL ? (tc_decl *)qs->decl : NULL;
                if (qd && qd->kind == TC_D_TYPE && qd->aliased && qd->aliased->kind == TC_T_INTERFACE &&
                    !prove_type_ctx(cc, self, qs, TC_REL_CONVERSION_FREE))
                    diag_at(cc, d->line, d->col, TC_RULE_IMPL_UNSATISFIED_REQUIREMENT, "class does not satisfy interface '%.*s' required by impl '%.*s'",
                            qd->namelen, qd->name, sd->namelen, sd->name);
            }
            continue;
        }
        if (d->ngenerics > 0 || (sd && sd->ngenerics > 0)) {
            if (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_INTERFACE) {
                if (!prove_type_ctx(cc, self, s, TC_REL_CONVERSION_FREE))
                    diag_general(cc, d->line, d->col, TC_RULE_TYPE_MISMATCH, "class does not satisfy declared interface '%.*s'", sd->namelen, sd->name);
            }
            continue;
        }
        if (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_INTERFACE) {
            if (!prove_type_ctx(cc, self, s, TC_REL_CONVERSION_FREE))
                diag_general(cc, d->line, d->col, TC_RULE_TYPE_MISMATCH, "class does not satisfy declared interface '%.*s'", sd->namelen, sd->name);
        }
    }
    cc->scope = saved_scope;
}

/* The class body itself: attribute initializers, method signatures (TCE33006 duplicate / TCE05005 generic
 * overload) and every method body. */
/* Definite assignment, the NO-`init` half of TCE33001.
 *
 * The per-path check lives in tc_chk_stmt.c and runs INSIDE an `init`, so a class declaring no
 * `init` at all was never checked — and `new C()` is legal without one. A non-nullable reference
 * attribute is then simply null, which is the type lying: reading it faults at runtime. The two
 * halves differ by one line of source:
 *
 *     class { let s: string   fn init() {}   … }    TCE33001 — the path assigns nothing
 *     class { let s: string                  … }    accepted, then `illegal access`
 *
 * The rule: a field must be initialized on every init function, because init can be
 * overloaded, unless the field is nullable, which defaults to null. The
 * per-init check already delivers the first half — every overload is checked separately, so an
 * overload that forgets is caught. A NULLABLE attribute is exempt because it really does default
 * to null: verified for reference nullables and for BNT scalars, whose null BIT the zeroed slot
 * sets (`int?`, `f64?`, `bool?`, a nullable enum and a nullable class all read as null unassigned).
 *
 * With no `init` there is no path that could assign anything, so a field initialiser is the only
 * remaining way to establish the value — which is what the message points at. */
static void check_class_attr_init(tc_check *cc, tc_decl *d, tc_type *b, tc_scope *hs) {
    if (b->kind != TC_T_CLASS) return;                    /* an `impl` is a partial bundle, never constructed */
    for (int mi = 0; mi < b->nmethods; mi++)
        if (name_eq(b->methods[mi].name, b->methods[mi].namelen, "init", 4)) return;   /* the per-path check has it */
    for (int a = 0; a < b->nattrs; a++) {
        tc_attr *at = &b->attrs[a];
        if (at->init || at->is_static || !at->type) continue;      /* own initialiser, or not per-instance */
        tc_sem *ft = tc_lower_type_scoped(cc->sem, hs, at->type);
        if (!ft || ft->kind == TCS_NULLABLE) continue;
        diag_at(cc, d->line, d->col, TC_RULE_CLASS_UNINITIALIZED_FIELD,
                "attribute '%.*s' is never assigned - the class declares no 'init'; give it an initializer, or make it nullable",
                at->namelen, at->name);
    }
}

static int sem_shared_handle(const tc_sem *t) {
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    return sem_std_shared(t);
}

void check_class_initializers(tc_check *cc, tc_decl *d, tc_type *b, tc_scope *hs) {
    tc_scope *saved = cc->scope;
    cc->scope = ann_scope(cc, hs, d);                     /* an initializer into a `T` attribute is judged with the class's parameters in scope */
    for (int k = 0; k < b->nattrs; k++) {                /* check attribute initializers */
        tc_attr *a = &b->attrs[k];
        cc->field_init_of = a->is_static ? NULL : b;
        tc_sem *at = a->type ? tc_lower_type_scoped(cc->sem, cc->scope, a->type) : (a->init ? attr_type(cc, d, a) : NULL);
        uint32_t aline = a->type ? a->type->line : (a->init ? a->init->line : 0);   /* record the attr's type for @Type */
        if (at && a->name && aline) record_type(cc, a->name, a->namelen, aline, at);
        if (a->is_static && !a->is_const && b->kind == TC_T_CLASS && at && at->kind != TCS_ERROR && !sem_shared_handle(at) && !sem_readonly(at))
            diag_at(cc, a->line, a->col, TC_RULE_CLASS_MUTABLE_STATIC,
                    "static attribute '%.*s' is mutable state: a static attribute is 'let static const', has a const type, or holds a shared<T> handle",
                    a->namelen, a->name);
        if (!a->type || !a->init) continue;
        if (at->kind == TCS_FUNCTION && a->init->kind == TC_E_LAMBDA) cc->lam_expected = at;
        fn_value_context(cc, a->init, at);
        tc_sem *it = type_of(cc, a->init);
        if (!assignable_ctx(cc, a->init, it, at)) {
            diag_general(cc, a->init->line, a->init->col, TC_RULE_TYPE_MISMATCH,
                         "attribute initializer does not satisfy the declared type");
            diag_explain(cc, it, at);
        }
    }
    cc->field_init_of = NULL;
    cc->scope = saved;
}

static void check_class_members(tc_check *cc, tc_decl *d, tc_type *b, tc_scope *hs) {
    check_class_initializers(cc, d, b, hs);
    for (int k = 0; k < b->nmethods; k++) {              /* TCE33006 dup method / TCE05005 generic overload */
        tc_method *mk = &b->methods[k];
        for (int j = 0; j < k; j++) {
            tc_method *mj = &b->methods[j];
            if (!tc_method_names_overlap(mk, mj)) continue;
            if (rest_overload(cc, mk->line, mk->col, mk->name, mk->namelen, mk->params, mk->nparams, mj->params, mj->nparams)) break;
            if (mk->ngenerics > 0 || mj->ngenerics > 0) {   /* generic methods can't be overloaded (any arity) */
                diag_at(cc, mk->line, mk->col, TC_RULE_FUNCTION_GENERIC_OVERLOAD, "generic methods cannot have multiple signatures");
                break;
            }
            if (mk->nparams != mj->nparams) continue;       /* distinct arity → valid overload */
            int ov = params_overlap(cc, hs, mk->params, mj->params, mk->nparams);   /* return-blind param compare */
            if (ov == 1) { diag_at(cc, mk->line, mk->col, TC_RULE_CLASS_DUPLICATE_MEMBER, "duplicate method '%.*s'", mk->namelen, mk->name); break; }
            if (ov == 2) { diag_at(cc, mk->line, mk->col, TC_RULE_FUNCTION_AMBIGUOUS_OVERLOAD, "ambiguous overload '%.*s': it differs from another only in 'mut' or a top-level 'const'", mk->namelen, mk->name); break; }
        }
    }
    for (int k = 0; k < b->nmethods; k++) {
        cc->scope = hs;
        check_method(cc, d, &b->methods[k], hs);
    }
}

/* Each `static { … }` block of a class, checked with `Self` in scope and `this` bound to the class
 * (records @Type and surfaces errors like any other body). */
static void check_class_static_blocks(tc_check *cc, tc_decl *d, tc_type *b, tc_scope *hs) {
    for (int sb = 0; sb < b->n_static_blocks; sb++) {    /* check static-block bodies (records @Type, surfaces errors) */
        if (!b->static_blocks[sb]) continue;
        tc_scope *ss = tc_scope_new(cc->scratch, hs); ss->fn_boundary = 1;
        tc_scope_add(ss, TC_SYM_TYPE, "Self", 4, d);
        for (int g = 0; g < d->ngenerics; g++) tc_scope_add(ss, TC_SYM_GENERIC, d->generics[g].name, d->generics[g].namelen, NULL);
        void *saveThis = cc->this_type; cc->this_type = tc_sem_nominal(cc->sem, d, d->name, d->namelen);
        int saveStatic = cc->in_static; cc->in_static = 1;
        cc->scope = ss;
        check_block(cc, b->static_blocks[sb], ss, NULL);
        cc->this_type = saveThis; cc->in_static = saveStatic;
    }
}

/* Body-phase checks for a CLASS or IMPL declaration: it satisfies each interface it declares, its attributes
 * and method signatures resolve in its HOME scope, every method body is checked, and each static block is
 * checked with `this` bound to the class. */
void check_body_class(tc_check *cc, tc_module *m, tc_scope *g, int i) {
    tc_decl *d = m->decls[i];
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return;
    tc_type *b = d->aliased;
    if (b->kind != TC_T_CLASS && b->kind != TC_T_IMPL) return;
    /* THE rule: a declaration's own annotations (supers, attributes, method signatures, bodies)
     * resolve in its HOME scope — its namespace chain over the module scope for a class hoisted
     * out of a namespace (`Counter.Tally` sees its sibling types), the module scope otherwise */
    tc_scope *hs = decl_home_scope(cc, d);
    cc->scope = hs;
    check_class_satisfies_supers(cc, d, b, hs);
    check_class_attr_init(cc, d, b, hs);
    check_class_members(cc, d, b, hs);
    cc->scope = g;
    check_class_static_blocks(cc, d, b, hs);
}

/* Body-phase checks for a `prototype V { … }`: each method body is checked with `this` bound to the TARGET
 * type declaration (alias-preserving); `Self` is that struct type with its type arguments (spec 3.1.19). */
void check_body_prototype(tc_check *cc, tc_module *m, tc_scope *g, int i) {
    tc_decl *d = m->decls[i];
    if (!d || d->kind != TC_D_PROTOTYPE || !d->name) return;
    tc_decl *pt = proto_target_decl(cc, d);
    tc_scope *hs = decl_home_scope(cc, d);            /* a namespaced prototype's bodies see its siblings */
    if (pt) for (int k = 0; k < d->nmethods; k++) { cc->scope = hs; check_method(cc, pt, &d->methods[k], hs); }
}
