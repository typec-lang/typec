/**
 * tc_cg_fn.c - Function bodies: free functions and monomorphic instantiations, class / impl / prototype methods, and
 * lambdas lifted to closures (free-variable capture); the function epilogue (fall-off terminator).
 */
#include "tc_cg.h"
#include "tc_chk.h"

typedef struct {
    const char **names; int *lens; unsigned char *raw; tc_expr **exprs; int n, cap, uses_this;
    const char **decl; int *dlens; int nd, dcap;      /* names the body itself binds: a let, a pattern, a nested lambda's parameter */
} idset;

static void idset_free(idset *s) {
    free(s->names); free(s->lens); free(s->raw); free(s->exprs); free(s->decl); free(s->dlens); free(s);
}

/* forward declarations (module-local) */
static void collect_ids_expr(tc_expr *e, idset *s);
static void collect_ids_stmt(tc_stmt *st, idset *s);

/* The entry of nested function `d` in this body, or NULL. */
cg_nested *nested_find(cg_ctx *cg, const tc_decl *d) {
    for (cg_nested *n = cg->nested; n; n = n->next) if (n->decl == d) return n;
    return NULL;
}

static tc_vreg func_ref(cg_ctx *cg, const char *name, int len, const tc_vreg *caps, int ncaps) {
    tc_vreg d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_FUNC_REF); in->dest = d; in->name = name; in->namelen = len; in->type = tc_ir_ptr_t(TC_IRP_CLOSURE);
    if (ncaps > 0) {
        in->vals = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)ncaps);
        memcpy(in->vals, caps, sizeof(tc_vreg) * (size_t)ncaps);
        in->nvals = ncaps;
    }
    return d;
}

/* A nested function as a value: its closure, or a new one over the captures it runs with. */
tc_vreg nested_value(cg_ctx *cg, cg_nested *n) {
    return n->closure != TC_VREG_NONE ? n->closure : func_ref(cg, n->name, n->len, n->caps, n->ncaps);
}

static cg_nested *nested_push(cg_ctx *cg, tc_decl *d, const char *name, int len, tc_vreg closure, tc_vreg *caps, int ncaps) {
    cg_nested *n = (cg_nested *)tc_arena_alloc(cg->arena, sizeof(*n));
    memset(n, 0, sizeof(*n));
    n->decl = d; n->name = name; n->len = len; n->closure = closure; n->caps = caps; n->ncaps = ncaps; n->next = cg->nested;
    cg->nested = n;
    return n;
}

static tc_ir_type reg_irtype(tc_ir_func *pf, tc_vreg r) {
    if ((int)r < pf->nparams + pf->nupvals) return pf->params[r].type;
    for (int c = 0; c < pf->ncode; c++) if (pf->code[c].dest == r) return pf->code[c].type;
    return tc_ir_void_t();
}

static int ids_has(const idset *s, const char *name, int len) {
    for (int i = 0; i < s->n; i++) if (s->lens[i] == len && memcmp(s->names[i], name, (size_t)len) == 0) return 1;
    return 0;
}

static void collect_ids_nested(const tc_decl *d, idset *s) {
    for (int i = 0; i < d->nparams; i++) collect_ids_expr(d->params[i].def, s);
    collect_ids_expr(d->body_expr, s); collect_ids_stmt(d->body_block, s);
}

/* A generic nested function that reads the body around it is lifted per type arguments where it is
 * used. What it reads is held here, as a closure holds it. With nothing to hold it is an ordinary
 * instantiation. */
static void hold_generic_nested(cg_ctx *cg, tc_decl *d) {
    idset *ids = calloc(1, sizeof *ids);
    if (!ids) abort();
    collect_ids_nested(d, ids);
    const char **names = tc_arena_alloc(cg->arena, sizeof(*names) * 64);
    int *lens = tc_arena_alloc(cg->arena, sizeof(*lens) * 64);
    tc_vreg *held = tc_arena_alloc(cg->arena, sizeof(*held) * 64);
    int nh = 0;
    for (int i = ids->uses_this ? -1 : 0; i < ids->n; i++) {
        const char *cap = i < 0 ? "this" : ids->names[i];
        int len = i < 0 ? 4 : ids->lens[i], own = len == d->namelen && memcmp(cap, d->name, (size_t)len) == 0;
        for (int j = 0; j < d->nparams && !own; j++)
            own = d->params[j].name && d->params[j].namelen == len && memcmp(d->params[j].name, cap, (size_t)len) == 0;
        tc_vreg pr = own ? TC_VREG_NONE : cg_lookup(cg, cap, len);
        if (pr == TC_VREG_NONE) continue;
        if (nh >= 64) { tc_diag_print(TC_RULE_TCE900, "closure capture capacity exceeded\n"); cg->fn->errors++; break; }
        held[nh] = tc_ir_new_reg(cg->fn);
        emit_mov(cg, held[nh], pr, reg_irtype(cg->fn, pr));
        if (cg_is_snull(cg, pr)) cg_mark_snull(cg, held[nh]);
        names[nh] = cap; lens[nh++] = len;
    }
    int reads_nested = 0;
    for (cg_nested *q = cg->nested; q && !reads_nested; q = q->next)
        reads_nested = (q->closure != TC_VREG_NONE || q->ncaps > 0 || !q->name) && ids_has(ids, q->decl->name, q->decl->namelen);
    idset_free(ids);
    if (!nh && !reads_nested) return;
    tc_vreg *caps = nh ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)nh) : NULL;
    const char **cn = nh ? (const char **)tc_arena_alloc(cg->arena, sizeof(char *) * (size_t)nh) : NULL;
    int *cl = nh ? (int *)tc_arena_alloc(cg->arena, sizeof(int) * (size_t)nh) : NULL;
    for (int i = 0; i < nh; i++) { caps[i] = held[i]; cn[i] = names[i]; cl[i] = lens[i]; }
    cg_nested *n = nested_push(cg, d, NULL, 0, TC_VREG_NONE, caps, nh);
    n->cap_names = cn; n->cap_lens = cl;
}

tc_decl *cg_checked_body(cg_ctx *cg, tc_decl *d, const tc_gbind *binds, int n) {
    if (!d->ngenerics) return d;
    if (d->ngenerics <= n && d->ngenerics <= TC_MAX_GENERICS) {
        tc_sem *args[TC_MAX_GENERICS];
        for (int i = 0; i < d->ngenerics; i++) args[i] = binds[i].type;
        tc_decl *body = tc_check_instance_body(cg->cc, d, args, d->ngenerics);
        if (body) return body;
    }
    tc_diag_print(TC_RULE_TCE900, "internal: missing checked instance of '%.*s'\n", d->namelen, d->name);
    cg->fn->errors++;
    return NULL;
}

const tc_method *cg_checked_method(cg_ctx *cg, const tc_decl *owner, const tc_method *me, const tc_gbind *binds, int n) {
    if (!n && !me->ngenerics && (!owner->ngenerics ||
        (me->is_static && owner->aliased && owner->aliased->kind == TC_T_CLASS))) return me;
    if (n <= TC_MAX_GENERICS * 2) {
        tc_sem *args[TC_MAX_GENERICS * 2];
        for (int i = 0; i < n; i++) args[i] = binds[i].type;
        const tc_method *body = tc_check_instance_method_body(cg->cc, owner, me, args, n);
        if (body) return body;
    }
    tc_diag_print(TC_RULE_TCE900, "internal: missing checked instance of '%.*s.%.*s'\n", owner->namelen, owner->name, me->namelen, me->name);
    cg->fn->errors++;
    return NULL;
}

/* The instance of generic nested function `n` at `binds`, as this body calls it. */
cg_nested *nested_instance(cg_ctx *cg, cg_nested *n, tc_gbind *binds, int nb) {
    for (cg_nested *q = n; q; q = q == n ? n->insts : q->next) {
        int same = q->name && q->nbinds == nb;
        for (int i = 0; same && i < nb; i++) same = q->binds[i].type == binds[i].type;
        if (same) return q;
    }
    for (cg_lifted *l = n->tree ? *n->tree : NULL; l; l = l->next) {
        int same = l->nbinds == nb;
        for (int i = 0; same && i < nb; i++) same = l->binds[i].type == binds[i].type;
        if (!same) continue;
        cg_nested *q = (cg_nested *)tc_arena_alloc(cg->arena, sizeof(*q));
        memset(q, 0, sizeof(*q));
        q->decl = n->decl; q->name = l->name; q->len = l->len; q->closure = TC_VREG_NONE;
        q->binds = l->binds; q->nbinds = nb; q->ncaps = l->ncaps; q->tree = n->tree;
        q->caps = l->ncaps ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)l->ncaps) : NULL;
        for (int i = 0; i < l->ncaps; i++) {
            int j = 0;
            while (j < n->ncaps && !(n->cap_lens[j] == l->cap_lens[i] && memcmp(n->cap_names[j], l->cap_names[i], (size_t)l->cap_lens[i]) == 0)) j++;
            if (j == n->ncaps) { tc_diag_print(TC_RULE_TCE900, "internal: instance capture '%.*s' not found\n", l->cap_lens[i], l->cap_names[i]); cg->fn->errors++; return NULL; }
            q->caps[i] = n->caps[j];
        }
        q->next = n->insts; n->insts = q;
        return q;
    }
    tc_decl *d = n->decl;
    const tc_decl *body = cg_checked_body(cg, d, binds, nb);
    if (!body) return NULL;
    tc_gbind *held = (tc_gbind *)tc_arena_alloc(cg->arena, sizeof(tc_gbind) * (size_t)(nb > 0 ? nb : 1));
    memcpy(held, binds, sizeof(tc_gbind) * (size_t)nb);
    tc_gbind *all = (tc_gbind *)tc_arena_alloc(cg->arena, sizeof(tc_gbind) * (size_t)(nb + cg->ngbinds + 1));
    int nall = 0;
    for (int i = 0; i < nb; i++) all[nall++] = binds[i];
    for (int i = 0; i < cg->ngbinds; i++) all[nall++] = cg->gbinds[i];
    tc_gbind *outer = cg->gbinds; int nouter = cg->ngbinds, nvars = cg->nvars;
    for (int i = 0; !n->name && i < n->ncaps; i++) cg_bind(cg, n->cap_names[i], n->cap_lens[i], n->caps[i]);
    cg->gbinds = all; cg->ngbinds = nall;
    tc_sem *rs = d->ret ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), d->ret) : (tc_sem *)d->sem_ret;
    if (rs) rs = tc_subst(cg->cc->sem, rs, all, nall);
    tc_sem signature; memset(&signature, 0, sizeof signature);
    signature.kind = TCS_FUNCTION; signature.elem = rs;
    tc_expr lambda; memset(&lambda, 0, sizeof lambda);
    lambda.kind = TC_E_LAMBDA; lambda.line = d->line; lambda.col = d->col;
    lambda.params = body->params; lambda.nparams = body->nparams;
    lambda.a = body->body_expr; lambda.block = body->body_block; lambda.is_cfn = d->is_cfn;
    lambda.sem = &signature;
    tc_vreg caps[64]; int ncaps = 0, nl = 0;
    cg_lifted **tree = n->tree;
    if (!tree) { tree = (cg_lifted **)tc_arena_alloc(cg->arena, sizeof(*tree)); *tree = NULL; }
    cg->nested_self = d; cg->nested_binds = held; cg->nested_nbinds = nb; cg->nested_tree = tree;
    const char *nm = lower_lambda(cg, &lambda, &nl, caps, &ncaps);
    cg->gbinds = outer; cg->ngbinds = nouter; cg->nvars = nvars;
    if (!nm) return NULL;
    cg_nested *q = (cg_nested *)tc_arena_alloc(cg->arena, sizeof(*q));
    memset(q, 0, sizeof(*q));
    q->decl = d; q->name = nm; q->len = nl; q->closure = TC_VREG_NONE; q->binds = held; q->nbinds = nb;
    q->ncaps = ncaps;
    q->caps = ncaps ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)ncaps) : NULL;
    for (int i = 0; i < ncaps; i++) q->caps[i] = caps[i];
    q->next = n->insts; n->insts = q;
    return q;
}

/* `TC_S_FNDECL`: the function is lifted here, in this body's instantiation. Without captures it is a
 * plain function and nothing runs at the declaration; with captures the closure is created here. */
void lower_s_fndecl(cg_ctx *cg, tc_stmt *s) {
    tc_decl *d = s->fndecl;
    if (!d) return;
    if (d->ngenerics > 0) { hold_generic_nested(cg, d); return; }
    tc_sem *rs = d->ret ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), d->ret) : (tc_sem *)d->sem_ret;
    if (rs && cg->ngbinds > 0) rs = tc_subst(cg->cc->sem, rs, cg->gbinds, cg->ngbinds);
    tc_sem *signature = tc_arena_alloc(cg->arena, sizeof *signature); memset(signature, 0, sizeof *signature);
    signature->kind = TCS_FUNCTION; signature->elem = rs;
    tc_expr *lambda = tc_arena_alloc(cg->arena, sizeof *lambda); memset(lambda, 0, sizeof *lambda);
    lambda->kind = TC_E_LAMBDA; lambda->line = d->line; lambda->col = d->col;
    lambda->params = d->params; lambda->nparams = d->nparams;
    lambda->a = d->body_expr; lambda->block = d->body_block; lambda->is_cfn = d->is_cfn;
    lambda->sem = signature;
    tc_vreg caps[64]; int ncaps = 0, nl = 0;
    cg->nested_self = d;
    const char *nm = lower_lambda(cg, lambda, &nl, caps, &ncaps);
    if (!nm) return;
    if (d->is_cfn) {
        for (int i = cg->prog->nfuncs - 1; i >= 0; i--)
            if (cg->prog->funcs[i]->namelen == nl && memcmp(cg->prog->funcs[i]->name, nm, (size_t)nl) == 0) { cg->prog->funcs[i]->is_coroutine = 1; break; }
        tc_vreg *held = ncaps ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)ncaps) : NULL;
        for (int i = 0; i < ncaps; i++) {                  /* the values at the declaration, as a closure holds them */
            tc_ir_func *pf = cg->fn;
            held[i] = tc_ir_new_reg(pf);
            emit_mov(cg, held[i], caps[i], reg_irtype(pf, caps[i]));
        }
        nested_push(cg, d, nm, nl, TC_VREG_NONE, held, ncaps);
        return;
    }
    nested_push(cg, d, nm, nl, ncaps ? func_ref(cg, nm, nl, caps, ncaps) : TC_VREG_NONE, NULL, 0);
}

/* `TC_E_LAMBDA`: lambda → lifted fn + closure (captures as upvalues) */
tc_vreg lower_e_lambda(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg caps[64]; int ncaps = 0;
    int nlen; const char *nm = lower_lambda(cg, e, &nlen, caps, &ncaps);
    if (!nm) return TC_VREG_NONE;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_FUNC_REF); in->dest = d; in->name = nm; in->namelen = nlen; in->type = tc_ir_ptr_t(TC_IRP_CLOSURE);
    if (e->mode == 7 || e->mode == 8) in->imm = 1;        /* a `when` body: the emitter builds an image when it can */
    if (ncaps > 0) { in->vals = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)ncaps); for (int i = 0; i < ncaps; i++) in->vals[i] = caps[i]; in->nvals = ncaps; }
    return d;
}

tc_vreg lower_e_with(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg ch = lower_expr(cg, e->a->a);
    if (e->mode) {
        tc_vreg body = lower_e_lambda(cg, e->b);
        tc_vreg status = tc_ir_new_reg(f);
        tc_ir_instr *send = tc_ir_emit(f, TC_IROP_CHAN_SEND);
        send->a = ch; send->b = body; send->dest = status;
        send->type = tc_ir_scalar_t(TC_IRS_U64); send->imm = 8; /* copied closure image */
        return status;
    }
    /* The builder never escapes: its captures are ordinary parameters, not a closure. The
     * message storage is opened first, so the copies lower_lambda makes of its lightweight
     * object captures are the message's. */
    tc_ir_instr* begin = tc_ir_emit(f, TC_IROP_ARENA_BEGIN); begin->a = ch;
    tc_vreg caps[64]; int ncaps = 0, nlen = 0;
    const char *name = lower_lambda(cg, e->b, &nlen, caps, &ncaps);
    if (!name) return TC_VREG_NONE;
    tc_sem *lt = expr_sem(cg, e->b);
    tc_ir_type rt = tc_codegen_irtype(lt->elem);
    tc_vreg val = tc_ir_new_reg(f);
    tc_ir_instr *call = tc_ir_emit(f, TC_IROP_CALL);
    call->name = name; call->namelen = nlen; call->dest = val; call->type = rt;
    call->nvals = ncaps;
    if (ncaps) {
        call->vals = tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)ncaps);
        call->arg_nb = tc_arena_alloc(cg->arena, (size_t)ncaps);
        for (int i = 0; i < ncaps; i++) {
            call->vals[i] = caps[i]; call->arg_nb[i] = cg_is_snull(cg, caps[i]) ? 1 : 0;
        }
    }
    call->dests = tc_arena_alloc(cg->arena, sizeof(tc_vreg)); call->dests[0] = val; call->ndests = 1;
    if (sem_scalar_nullable(lt->elem)) { cg_mark_snull(cg, val); f->has_bnt = 1; }
    tc_vreg msg = tc_ir_new_reg(f);
    tc_ir_instr *end = tc_ir_emit(f, TC_IROP_ARENA_END);
    end->a = val; end->dest = msg; end->type = tc_ir_scalar_t(TC_IRS_U64);
    end->imm = (sem_scalar_nullable(lt->elem) ? 1 : 0) | (rt.tag == TC_IRT_PTR ? 2 : 0);
    tc_vreg st = tc_ir_new_reg(f);
    tc_ir_instr *send = tc_ir_emit(f, TC_IROP_CHAN_SEND);
    send->a = ch; send->b = msg; send->dest = st;
    send->type = tc_ir_scalar_t(TC_IRS_U64); send->imm = 10; /* prefix mode 4 */
    return st;
}

/* `TC_E_WHEN`: the checker built `h.post(body)` or `h.ask(body)` in e->c. A `when` expression whose
 * result is a scalar (the body lambda carries mode 7) replies through the VM instead of a reply
 * channel: a token is made here, the body takes it as a hidden upvalue and ends in ASK_REPLY
 * (lower_lambda), and the caller parks on it with ASK_WAIT. ASK_WAIT also takes the post's
 * status: a body the mailbox refused (closed) is never answered, so the asker fails at once. */
tc_vreg lower_e_when(cg_ctx *cg, tc_expr *e) {
    if (!(e->mode == 1 && e->b && e->b->mode == 7)) return lower_expr(cg, e->c);
    tc_ir_func *f = cg->fn;
    /* The token is minted by lower_lambda when it reaches the body, which is after the handle
     * expression has run: a `when` nested in the handle has then completed, and no I/O wait of
     * the handle can move the asker's generation on under a token already minted. The
     * enclosing `when`'s state is kept across this one. */
    tc_vreg prev_tok = cg->when_tok; int prev_set = cg->when_tok_set;
    cg->when_tok = TC_VREG_NONE; cg->when_tok_set = 1;
    tc_vreg st = lower_expr(cg, e->c);
    tc_vreg tok = cg->when_tok;
    cg->when_tok = prev_tok; cg->when_tok_set = prev_set;
    if (tok == TC_VREG_NONE) {                                    /* no body was lowered: never expected */
        tok = tc_ir_new_reg(f);
        tc_ir_instr *ti = tc_ir_emit(f, TC_IROP_ASK_TOKEN); ti->dest = tok; ti->type = tc_ir_scalar_t(TC_IRS_U64);
    }
    if (st == TC_VREG_NONE) {                                     /* no status: never expected, read as Ok */
        st = tc_ir_new_reg(f);
        tc_ir_instr *zi = tc_ir_emit(f, TC_IROP_CONST_INT); zi->dest = st; zi->imm = 0; zi->type = tc_ir_scalar_t(TC_IRS_U64);
    }
    tc_sem *rs = expr_sem(cg, e);
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *wi = tc_ir_emit(f, TC_IROP_ASK_WAIT); wi->dest = d; wi->a = tok; wi->b = st; wi->type = tc_codegen_irtype(rs);
    if (sem_scalar_nullable(rs)) { cg_mark_snull(cg, d); f->has_bnt = 1; }
    if (e->detached) {                                            /* the asker's own copy: it may change it */
        tc_vreg own = tc_ir_new_reg(f);
        tc_ir_instr *ci = tc_ir_emit(f, TC_IROP_STR_OP); ci->dest = own; ci->a = d; ci->imm = 0x1F; ci->type = tc_codegen_irtype(rs);
        return own;
    }
    return d;
}

/* Append the implicit fall-off terminator only when the body can actually fall off — a body whose
 * LAST instruction is already an unconditional ret doesn't get a second, unreachable one. The
 * checker refuses a coroutine body whose end is reachable (TCE05030); the terminator there only
 * closes the code after a `return` or `while true`, and it throws, never a silent FS_RET that would leave the
 * process from inside the coroutine frame. */
static void emit_fallthrough_ret(cg_ctx *cg) {
    tc_ir_func *f = cg->fn;
    if (f->ncode > 0 && (f->code[f->ncode - 1].op == TC_IROP_RET || f->code[f->ncode - 1].op == TC_IROP_THROW)) return;
    if (f->is_coroutine) {
        tc_vreg m = tc_ir_new_reg(f);
        tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST);
        sc->dest = m; sc->name = "coroutine body fell off the end"; sc->namelen = 31; sc->type = tc_ir_ptr_t(TC_IRP_STRING);
        tc_ir_instr *th = tc_ir_emit(f, TC_IROP_THROW); th->a = m; th->imm = TV_TRAP_UNREACHABLE;
        return;
    }
    emit_ret(cg, TC_VREG_NONE);
}

/* A resume writes the parameter slots, which then belong to the suspended `yield` (it reads its
 * inputs from them). The body's parameters are copies made on entry, so they keep their values. */
static void coro_copy_params(cg_ctx *cg) {
    tc_ir_func *f = cg->fn;
    for (int i = 0; i < f->nparams; i++) {
        if (!f->params[i].name) continue;
        tc_vreg r = (tc_vreg)i, c = tc_ir_new_reg(f);
        tc_ir_instr *mv = tc_ir_emit(f, TC_IROP_MOV); mv->dest = c; mv->a = r; mv->type = f->params[i].type;
        if (cg_is_snull(cg, r)) { mv->imm = 1; cg_mark_snull(cg, c); }
        cg_bind(cg, f->params[i].name, f->params[i].namelen, c);
    }
}

/* Global slots are laid out pointer-first (GC prefix roots); their initializers run in the checker's order. */
typedef struct { uint64_t order; int gi; } gslot;
static int gslot_cmp(const void *pa, const void *pb) {
    const gslot *x = (const gslot *)pa, *y = (const gslot *)pb;
    if (x->order != y->order) return x->order < y->order ? -1 : 1;
    return x->gi - y->gi;
}

/* Lower a (possibly generic) function. For a monomorphic instantiation, `name`/`gbinds`
 * override the decl name and bind its type params to concrete types. */
tc_ir_func *lower_fn_inst(cg_ctx *parent, tc_decl *d, const char *name, int namelen, tc_gbind *gbinds, int ngbinds) {
    cg_ctx cg; memset(&cg, 0, sizeof cg);
    cg.arena = parent->arena; cg.cc = parent->cc; cg.mono = parent->mono; cg.mod = parent->mod; cg.prog = parent->prog;
    cg.gbinds = gbinds; cg.ngbinds = ngbinds; cg.ns = d->parent_ns ? d->parent_ns : parent->ns;
    const char *prev_src = tc_scope_cur_src();                 /* names resolve as THIS declaration's file sees them (unit of work) */
    tc_scope_prefer_src(d->src_path, cg.mod);
    int dnl = d->namelen; const char *dnm = name ? NULL : fn_ir_name(&cg, d, &dnl);
    tc_ir_func *f = tc_ir_func_new(cg.arena, name ? name : dnm, name ? namelen : dnl);
    f->file = tc_scope_cur_src(); f->line = d->line;
    cg.fn = f;
    if (d->is_cfn) f->is_coroutine = 1;                        /* cfn → coroutine function flag (TV_FUNC_COROUTINE) */
    for (int i = 0; i < d->nparams; i++) tc_ir_new_reg(f);
    f->is_entry = !name && !d->parent_ns && d->namelen == 4 && memcmp(d->name, "main", 4) == 0 &&
                  (!cg.cc || !cg.cc->path || !d->src_path || strcmp(d->src_path, cg.cc->path) == 0);
    if (f->is_entry && cg.prog) {
        int ngl = cg.prog->nglobals;
        int nblocks = 0;
        for (int di = 0; cg.mod && di < cg.mod->ndecls; di++) {
            tc_decl *cd2 = cg.mod->decls[di];
            if (cd2 && cd2->kind == TC_D_TYPE && cd2->aliased && cd2->aliased->kind == TC_T_CLASS) nblocks += cd2->aliased->n_static_blocks;
        }
        typedef struct { tc_decl *cls; tc_stmt *block; } sblock;
        sblock *blocks = (sblock *)tc_arena_alloc(cg.arena, sizeof(sblock) * (size_t)(nblocks > 0 ? nblocks : 1));
        int nseq = ngl;
        gslot *seq = (gslot *)tc_arena_alloc(cg.arena, sizeof(gslot) * (size_t)(ngl + nblocks > 0 ? ngl + nblocks : 1));
        for (int gi = 0; gi < ngl; gi++) { seq[gi].order = cg.prog->globals[gi].order; seq[gi].gi = gi; }
        nblocks = 0;
        for (int di = 0; cg.mod && di < cg.mod->ndecls; di++) {   /* class `static { … }` blocks: each at its place among the initializers */
            tc_decl *cd2 = cg.mod->decls[di];
            if (!cd2 || cd2->kind != TC_D_TYPE || !cd2->aliased || cd2->aliased->kind != TC_T_CLASS) continue;
            for (int sb = 0; sb < cd2->aliased->n_static_blocks; sb++) {
                if (!cd2->aliased->static_blocks[sb]) continue;
                int rank = cd2->aliased->static_block_rank[sb];
                blocks[nblocks].cls = cd2; blocks[nblocks].block = cd2->aliased->static_blocks[sb];
                seq[nseq].order = rank ? (uint64_t)(rank - 1) : UINT64_MAX; seq[nseq].gi = ngl + nblocks;   /* a block the order does not place runs last */
                nseq++; nblocks++;
            }
        }
        qsort(seq, (size_t)nseq, sizeof(gslot), gslot_cmp);
        for (int k = 0; k < nseq; k++) {                        /* prologue: evaluate + store the module consts, in initialization order */
            int gi = seq[k].gi;
            if (gi >= ngl) {
                sblock *sb = &blocks[gi - ngl];
                tc_scope_prefer_src(sb->cls->src_path, cg.mod);  /* the block resolves names as the class's file and namespace see them */
                cg.ns = sb->cls->parent_ns;
                f->file = tc_scope_cur_src();
                lower_stmt(&cg, sb->block);
                continue;
            }
            tc_ir_global *g = &cg.prog->globals[gi];
            if (!g->init) continue;
            tc_scope_prefer_src(g->src, cg.mod);                /* the initializer resolves names as ITS file and namespace see them */
            f->file = tc_scope_cur_src();
            cg.ns = g->ns;
            if (g->dsource) {                                   /* one evaluation, stored into each name's slot */
                int first = 1;
                for (int j = 0; j < k; j++) first &= seq[j].gi >= ngl || cg.prog->globals[seq[j].gi].dsource != g->dsource;
                if (first) lower_global_pattern(&cg, (tc_vardecl *)g->dsource);
                continue;
            }
            if (g->snull && ((tc_expr *)g->init)->kind == TC_E_NULL) continue;   /* its presence slot starts at zero */
            tc_decl member = { .parent_ns = g->ns };
            tc_scope *home = tc_scope_decl_home(cg.arena, cg.cc->scope, cg.cc->scope, &member);
            tc_sem *declared = g->annotation ? tc_lower_type_scoped(cg.cc->sem, home, g->annotation) : NULL;
            tc_vreg v = lower_expr_as(&cg, (tc_expr *)g->init, declared);
            if (v == TC_VREG_NONE) continue;
            if (!cg_is_snull(&cg, v)) v = coerce_scalar(&cg, v, lowered_irtype(&cg, (tc_expr *)g->init, declared), g->type);
            v = bool_norm2(&cg, v, g->type);   /* bool store boundary: 0/1 */
            f->current_line = ((tc_expr *)g->init)->line;
            cg_global_store(&cg, gi, v);
            f->current_line = 0;
        }
        tc_scope_prefer_src(d->src_path, cg.mod);
        f->file = tc_scope_cur_src();
        cg.ns = d->parent_ns ? d->parent_ns : parent->ns;
    }

    /* params occupy registers 0..nparams-1 */
    if (d->nparams > 0) {
        tc_ir_param *ps = (tc_ir_param *)tc_arena_alloc(cg.arena, sizeof(tc_ir_param) * (size_t)d->nparams);
        for (int i = 0; i < d->nparams; i++) {
            tc_vreg r = (tc_vreg)i;
            ps[i].name = d->params[i].name; ps[i].namelen = d->params[i].namelen;
            ps[i].type = d->params[i].type ? lower_irtype(&cg, d->params[i].type) : tc_ir_void_t();
            if (d->params[i].name) cg_bind(&cg, d->params[i].name, d->params[i].namelen, r);
            if (d->params[i].type) {                              /* nullable-scalar param carries a null bit */
                tc_sem *psem = tc_lower_type_scoped(cg.cc->sem, cg_scope(&cg), d->params[i].type);
                if (cg.ngbinds > 0 && psem) psem = tc_subst(cg.cc->sem, psem, cg.gbinds, cg.ngbinds);
                if (sem_scalar_nullable(psem)) { cg_mark_snull(&cg, r); f->has_bnt = 1; }
            }
        }
        f->params = ps; f->nparams = d->nparams;
    }

    {   /* return slot(s): the annotation, else the checker's inferred return — one rule */
        tc_sem *rs = fn_ret_sem(&cg, d);
        set_ret_types(&cg, f, rs);
        cg.ret_sem = rs;                 /* expected type for `return <literal>` */
    }

    if (f->is_coroutine) coro_copy_params(&cg);
    d = cg_checked_body(&cg, d, gbinds, ngbinds);
    if (d && d->body_expr) lower_return(&cg, d->body_expr);
    else if (d && d->body_block) { lower_stmt(&cg, d->body_block); emit_fallthrough_ret(&cg); }  /* fall-off terminator (skipped when the body already returned) */
    free(cg.snull); free(cg.b01); free(cg.ovr_e); free(cg.ovr_s); free(cg.pre);
    tc_scope_prefer_src(prev_src, cg.mod);
    return f;
}

tc_ir_func *lower_fn(cg_ctx *parent, tc_decl *d) { return lower_fn_inst(parent, d, NULL, 0, NULL, 0); }

static void idset_add(idset *s, tc_expr *e, int raw) {
    const char *nm = e->name; int len = e->namelen;
    if (!nm) return;
    for (int i = 0; i < s->n; i++) if (s->lens[i] == len && memcmp(s->names[i], nm, (size_t)len) == 0) { s->raw[i] |= raw; return; }
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 32;
        s->names = realloc(s->names, sizeof *s->names * (size_t)s->cap);
        s->lens = realloc(s->lens, sizeof *s->lens * (size_t)s->cap);
        s->raw = realloc(s->raw, (size_t)s->cap);
        s->exprs = realloc(s->exprs, sizeof *s->exprs * (size_t)s->cap);
        if (!s->names || !s->lens || !s->raw || !s->exprs) abort();
    }
    s->names[s->n] = nm; s->lens[s->n] = len; s->raw[s->n] = raw; s->exprs[s->n] = e; s->n++;
}

static void idset_decl(idset *s, const char *nm, int len) {
    if (!nm) return;
    for (int i = 0; i < s->nd; i++) if (s->dlens[i] == len && memcmp(s->decl[i], nm, (size_t)len) == 0) return;
    if (s->nd == s->dcap) {
        s->dcap = s->dcap ? s->dcap * 2 : 32;
        s->decl = realloc(s->decl, sizeof *s->decl * (size_t)s->dcap);
        s->dlens = realloc(s->dlens, sizeof *s->dlens * (size_t)s->dcap);
        if (!s->decl || !s->dlens) abort();
    }
    s->decl[s->nd] = nm; s->dlens[s->nd] = len; s->nd++;
}

static int ids_declared(const idset *s, const char *name, int len) {
    for (int i = 0; i < s->nd; i++) if (s->dlens[i] == len && memcmp(s->decl[i], name, (size_t)len) == 0) return 1;
    return 0;
}

static void collect_pat_decls(tc_expr *p, idset *s) {
    if (!p) return;
    if (p->kind == TC_E_IDENT) idset_decl(s, p->name, p->namelen);
    collect_pat_decls(p->a, s); collect_pat_decls(p->b, s); collect_pat_decls(p->c, s);
    for (int i = 0; i < p->nlist; i++) collect_pat_decls(p->list[i], s);
}

static void collect_ids_expr(tc_expr *e, idset *s) {
    if (!e) return;
    if (e->kind == TC_E_IDENT) idset_add(s, e, e->mode != 11);
    if (e->kind == TC_E_THIS) s->uses_this = 1;
    if (e->kind == TC_E_LAMBDA) for (int i = 0; i < e->nparams; i++) idset_decl(s, e->params[i].name, e->params[i].namelen);
    collect_ids_expr(e->a, s); collect_ids_expr(e->b, s); collect_ids_expr(e->c, s);
    for (int i = 0; i < e->nlist; i++) collect_ids_expr(e->list[i], s);
    for (int i = 0; i < e->ncases; i++) { collect_pat_decls(e->cases[i].pat, s); collect_ids_expr(e->cases[i].pat, s); collect_ids_expr(e->cases[i].guard, s); collect_ids_expr(e->cases[i].body, s); }
    /* Nested lambdas INCLUDED: a variable free in an inner lambda is free in this one too, and only
     * this one can capture it from the enclosing frame and hand it down (`fn(x) { return fn(y) {
     * return fn(z) { x + y + z } } }` — the middle lambda must capture `x` it never mentions itself).
     * Over-approximation is harmless: an id that is really the inner lambda's own parameter is not
     * an enclosing local, so lower_lambda's cg_lookup filter drops it. */
    if (e->block) collect_ids_stmt(e->block, s);
    for (int i = 0; i < e->nparams; i++) collect_ids_expr(e->params[i].def, s);
}

static void collect_ids_stmt(tc_stmt *st, idset *s) {
    if (!st) return;
    for (int i = 0; i < st->nstmts; i++) collect_ids_stmt(st->stmts[i], s);
    for (int i = 0; i < st->nvars; i++) {
        collect_ids_expr(st->vars[i].init, s);
        idset_decl(s, st->vars[i].name, st->vars[i].namelen);
        for (int k = 0; k < st->vars[i].ndelems; k++) idset_decl(s, st->vars[i].delems[k], st->vars[i].delemlens[k]);
    }
    collect_ids_expr(st->expr, s); collect_ids_expr(st->cond, s); collect_ids_expr(st->update, s);
    collect_ids_expr(st->iter, s); collect_ids_expr(st->iter_end, s); collect_ids_expr(st->iter_step, s);
    idset_decl(s, st->var1, st->var1len); idset_decl(s, st->var2, st->var2len);
    collect_ids_stmt(st->then_s, s); collect_ids_stmt(st->else_s, s); collect_ids_stmt(st->init, s);
    for (int i = 0; i < st->nscases; i++) { collect_ids_expr(st->scases[i].body_expr, s); collect_ids_stmt(st->scases[i].body_block, s); }
    if (st->fndecl) {                                    /* what a nested function reads, this body hands down */
        for (int i = 0; i < st->fndecl->nparams; i++) collect_ids_expr(st->fndecl->params[i].def, s);
        collect_ids_expr(st->fndecl->body_expr, s); collect_ids_stmt(st->fndecl->body_block, s);
    }
}

/* Lift a lambda to a fresh top-level IR function `$lambdaN`, add it to the program, and return
 * its name. Free variables that resolve to enclosing locals become upvalues: bound to vregs
 * [nparams..nparams+ncaps-1] (injected by FS_CALL_CL); `cap_regs`/`ncaps` report the parent
 * registers to push into the closure. */
const char *lower_lambda(cg_ctx *parent, tc_expr *e, int *outlen, tc_vreg *cap_regs, int *ncaps) {
    cg_ctx *cg = calloc(1, sizeof *cg);
    idset *ids = calloc(1, sizeof *ids);
    if (!cg || !ids) abort();
    cg->arena = parent->arena; cg->cc = parent->cc; cg->mono = parent->mono; cg->mod = parent->mod; cg->prog = parent->prog;
    cg->ns = parent->ns;
    cg->self_sem = parent->self_sem; cg->this_sem = parent->this_sem;
    cg->gbinds = parent->gbinds; cg->ngbinds = parent->ngbinds;   /* a lambda in an instance is lowered for that instance's type arguments */
    tc_decl *self = parent->nested_self; parent->nested_self = NULL;
    tc_gbind *self_binds = parent->nested_binds; int self_nbinds = parent->nested_nbinds;
    cg_lifted **self_tree = parent->nested_tree;
    parent->nested_binds = NULL; parent->nested_nbinds = 0; parent->nested_tree = NULL;
    cg->nested = parent->nested;
    cg->impl_bundle = parent->impl_bundle; cg->implb = parent->implb; cg->implblens = parent->implblens; cg->nimplb = parent->nimplb;
    const char *encl = parent->fn ? parent->fn->name : "";   /* deterministic, globally-unique lambda name */
    int encllen = parent->fn ? parent->fn->namelen : 0;
    int idx = parent->nlambdas++;
    char *nm = (char *)tc_arena_alloc(cg->arena, (size_t)(encllen + 24));
    int nl = snprintf(nm, (size_t)(encllen + 24), "%.*s$L%d", encllen, encl, idx);
    tc_ir_func *f = tc_ir_func_new(cg->arena, nm, nl);
    f->file = tc_scope_cur_src(); f->line = e->line;
    f->is_arena_body = e->mode == 9;
    f->is_coroutine = e->is_cfn != 0;                             /* TV_FUNC_COROUTINE + yield slot */
    cg->fn = f;

    if (e->nparams > 0) {                                         /* params → vregs 0..nparams-1 */
        tc_ir_param *ps = (tc_ir_param *)tc_arena_alloc(cg->arena, sizeof(tc_ir_param) * (size_t)e->nparams);
        for (int i = 0; i < e->nparams; i++) {
            tc_vreg r = tc_ir_new_reg(f);
            ps[i].name = e->params[i].name; ps[i].namelen = e->params[i].namelen;
            /* an inferred param carries the type the checker gave it (contextual typing), so a body
             * that calls a method on it dispatches on the real class, not on `any` */
            tc_sem *lpsem = e->params[i].type ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), e->params[i].type)
                                              : (tc_sem *)e->params[i].sem;
            if (lpsem && cg->ngbinds > 0) lpsem = tc_subst(cg->cc->sem, lpsem, cg->gbinds, cg->ngbinds);
            ps[i].type = e->params[i].type ? lower_irtype(cg, e->params[i].type)
                       : (lpsem ? tc_codegen_irtype(lpsem) : tc_ir_void_t());
            if (e->params[i].name) cg_bind(cg, e->params[i].name, e->params[i].namelen, r);
            if (lpsem && sem_scalar_nullable(lpsem)) { cg_mark_snull(cg, r); f->has_bnt = 1; }   /* nullable-scalar param carries a null bit */
        }
        f->params = ps; f->nparams = e->nparams;
    }

    /* determine captures: referenced idents that resolve to an enclosing local (not a lambda param) */
    if (e->a) collect_ids_expr(e->a, ids); else if (e->block) collect_ids_stmt(e->block, ids);
    for (cg_nested *n = parent->nested; n; n = n->next)    /* a generic one is lifted from here: this body needs what it reads */
        if (!n->name && n->decl != self && ids_has(ids, n->decl->name, n->decl->namelen)) collect_ids_nested(n->decl, ids);
    int nc = 0;
    const char **cap_names = calloc(64, sizeof *cap_names); int *cap_lens = calloc(64, sizeof *cap_lens);
    unsigned char *cap_copy = calloc(64, 1); tc_expr **cap_exprs = calloc(64, sizeof *cap_exprs);
    if (!cap_names || !cap_lens || !cap_copy || !cap_exprs) abort();
    /* Reserve the receiver before ordinary names; nested bodies need the same reference. */
    for (int i = ids->uses_this ? -1 : 0; i < ids->n; i++) {
        const char *cap_name = i < 0 ? "this" : ids->names[i];
        int cap_len = i < 0 ? 4 : ids->lens[i];
        int is_param = 0;
        for (int j = 0; j < e->nparams; j++)
            if (e->params[j].namelen == cap_len && e->params[j].name && memcmp(e->params[j].name, cap_name, (size_t)cap_len) == 0) { is_param = 1; break; }
        if (is_param) continue;
        if (self && i >= 0 && self->namelen == cap_len && memcmp(self->name, cap_name, (size_t)cap_len) == 0) continue;
        tc_vreg pr = cg_lookup(parent, cap_name, cap_len);   /* an enclosing local → capture */
        if (pr == TC_VREG_NONE) {
            if (i < 0) { tc_diag_print(TC_RULE_TCE900, "closure receiver has no enclosing register\n"); f->errors++; }
            continue;
        }
        if (nc >= 64) {
            tc_diag_print(TC_RULE_TCE900, "closure capture capacity exceeded\n"); f->errors++;
            continue;
        }
        tc_vreg ur = tc_ir_new_reg(f);                            /* upvalue reg (vreg nparams+nc) */
        cg_bind(cg, cap_name, cap_len, ur);
        if (cg_is_snull(parent, pr)) { cg_mark_snull(cg, ur); f->has_bnt = 1; }
        cap_names[nc] = cap_name; cap_lens[nc] = cap_len;
        cap_copy[nc] = i >= 0 && !ids->raw[i]; cap_exprs[nc] = i >= 0 ? ids->exprs[i] : NULL; cap_regs[nc++] = pr;
    }
    for (cg_nested *n = parent->nested; n; n = n->next) {   /* the nested functions it uses that hold captures */
        int used = 0;
        for (int i = 0; i < ids->n && !used; i++) used = ids->lens[i] == n->decl->namelen && memcmp(ids->names[i], n->decl->name, (size_t)n->decl->namelen) == 0;
        for (cg_nested *q = cg->nested; q != parent->nested && used; q = q->next) used = q->decl != n->decl;
        for (cg_nested *q = parent->nested; q != n && used; q = q->next) used = q->decl != n->decl;
        if (!used) continue;
        if (n->decl == self) continue;
        int cfn_caps = n->closure == TC_VREG_NONE && (n->decl->is_cfn || n->decl->ngenerics > 0);
        int count = cfn_caps ? n->ncaps : (n->closure != TC_VREG_NONE || n->ncaps > 0) ? 1 : 0;
        if (!count && n->name) continue;
        if (nc + count > 64) { tc_diag_print(TC_RULE_TCE900, "closure capture capacity exceeded\n"); f->errors++; continue; }
        tc_vreg *ur = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)count);
        for (int k = 0; k < count; k++) {
            ur[k] = tc_ir_new_reg(f);
            cap_names[nc] = n->decl->name; cap_lens[nc] = n->decl->namelen;
            cap_regs[nc++] = cfn_caps ? n->caps[k] : nested_value(parent, n);
        }
        cg_nested *h = nested_push(cg, n->decl, n->name, n->len, cfn_caps ? TC_VREG_NONE : ur[0], cfn_caps ? ur : NULL, cfn_caps ? count : 0);
        h->cap_names = n->cap_names; h->cap_lens = n->cap_lens; h->binds = n->binds; h->nbinds = n->nbinds; h->tree = n->tree;
    }
    if (self) {                                                   /* inside itself: called directly, with the captures it runs with */
        tc_vreg *own = nc ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)nc) : NULL;
        for (int i = 0; i < nc; i++) own[i] = e->nparams + i;
        cg_nested *me = nested_push(cg, self, nm, nl, TC_VREG_NONE, own, nc);
        me->binds = self_binds; me->nbinds = self_nbinds; me->tree = self_tree;
        if (self_tree) {
            const char **names = nc ? (const char **)tc_arena_alloc(cg->arena, sizeof(char *) * (size_t)nc) : NULL;
            int *lens = nc ? (int *)tc_arena_alloc(cg->arena, sizeof(int) * (size_t)nc) : NULL;
            for (int i = 0; i < nc; i++) { names[i] = cap_names[i]; lens[i] = cap_lens[i]; }
            me->cap_names = names; me->cap_lens = lens;
            cg_lifted *l = (cg_lifted *)tc_arena_alloc(cg->arena, sizeof(*l));
            l->binds = self_binds; l->nbinds = self_nbinds; l->name = nm; l->len = nl;
            l->cap_names = names; l->cap_lens = lens; l->ncaps = nc; l->next = *self_tree;
            *self_tree = l;
        }
    }
    tc_vreg tok_up = TC_VREG_NONE;                                /* a `when` expression body: the reply token */
    if (e->mode == 7 && parent->when_tok_set && nc >= 64) {      /* no upvalue left for the token: the body could
                                                                   * not answer, and its asker would wait forever */
        tc_diag_print(TC_RULE_TCE900, "a 'when' expression body captures %d variables; it may capture at most 63 (in '%.*s')\n",
                nc, parent->fn ? parent->fn->namelen : 0, parent->fn ? parent->fn->name : "");
        f->errors++;
    }
    if (e->mode == 7 && parent->when_tok_set && nc < 64) {
        if (parent->when_tok == TC_VREG_NONE) {                   /* minted here, in the parent, just before the body */
            parent->when_tok = tc_ir_new_reg(parent->fn);
            tc_ir_instr *ti = tc_ir_emit(parent->fn, TC_IROP_ASK_TOKEN); ti->dest = parent->when_tok; ti->type = tc_ir_scalar_t(TC_IRS_U64);
        }
        tok_up = tc_ir_new_reg(f);
        cg_bind(cg, "__when_tok", 10, tok_up);
        cap_names[nc] = "__when_tok"; cap_lens[nc] = 10; cap_regs[nc++] = parent->when_tok;
        f->is_ask_body = 1;                                       /* the token is the last upvalue: an owner that
                                                                   * ends finds it there (TV_FUNC_ASK_BODY) */
    }
    f->nupvals = nc;

    /* Upvalues carry their types in f->params[nparams..nparams+nupvals) — the emitter picks
     * PUSH_ENV vs PUSH_ENV_PTR from them and the GC maps root ptr upvalues from entry. The
     * type comes from the PARENT's view of the captured vreg (its param/upval slot, or the
     * instruction that defined it — captures are always bound before the lambda expression). */
    if (nc > 0) {
        tc_ir_func *pf = parent->fn;
        tc_ir_param *all = (tc_ir_param *)tc_arena_alloc(cg->arena, sizeof(tc_ir_param) * (size_t)(f->nparams + nc));
        for (int i = 0; i < f->nparams; i++) all[i] = f->params[i];
        for (int i = 0; i < nc; i++) {
            tc_ir_type ut = tc_ir_void_t();
            tc_vreg pr = cap_regs[i];
            if (pf && (int)pr < pf->nparams + pf->nupvals) ut = pf->params[pr].type;
            else if (pf) {
                for (int c = 0; c < pf->ncode; c++) {
                    const tc_ir_instr *pin = &pf->code[c];
                    if (pin->dest == pr) { ut = pin->type; break; }
                    int k = 0;
                    while (k < pin->ndests && pin->dests[k] != pr) k++;
                    if (k < pin->ndests) { ut = pin->desttypes ? pin->desttypes[k] : pin->type; break; }
                }
            }
            int copy_capture = e->mode == 9 && cap_copy[i] && ut.tag == TC_IRT_PTR &&
                (ut.u.ptr == TC_IRP_STRING || ut.u.ptr == TC_IRP_ARRAY);
            int shadowed = ids_declared(ids, cap_names[i], cap_lens[i]);   /* the body binds the name itself: the checker
                                                                              * saw the inner binding, this outer one may be dead */
            if (e->mode == 9 && ut.tag == TC_IRT_PTR && !copy_capture && shadowed &&
                ut.u.ptr != TC_IRP_STRING && ut.u.ptr != TC_IRP_STRUCT && ut.u.ptr != TC_IRP_VARIANT) {
                /* never lightweight, never read as the outer value (the checker admits no such use): passed uncopied, unused */
            } else if (e->mode == 9 && ut.tag == TC_IRT_PTR && !copy_capture) {   /* a lightweight capture: one message-owned copy, made before the body runs */
                tc_sem *cs = cap_exprs[i] ? expr_sem(parent, cap_exprs[i]) : NULL;
                if (cs && tc_lightweight(parent->cc, cs) == 1) {
                    tc_vreg copy = tc_ir_new_reg(pf);
                    tc_ir_instr *ci = tc_ir_emit(pf, TC_IROP_STR_OP); ci->dest = copy; ci->a = cap_regs[i]; ci->imm = 0x20; ci->type = ut;
                    cap_regs[i] = copy;
                } else {
                    tc_diag_print(TC_RULE_BUILDER_INELIGIBLE_CAPTURE, "message builder capture '%.*s' is not a lightweight value\n", cap_lens[i], cap_names[i]);
                    f->errors++;
                }
            } else if (e->mode == 9 && ut.tag != TC_IRT_SCALAR && !copy_capture) {
                tc_diag_print(TC_RULE_BUILDER_INELIGIBLE_CAPTURE, "message builder capture '%.*s' is not a lightweight value\n", cap_lens[i], cap_names[i]);
                f->errors++;
            }
            all[f->nparams + i].name = cap_names[i]; all[f->nparams + i].namelen = cap_lens[i];
            all[f->nparams + i].type = ut;
        }
        f->params = all;                                           /* nparams unchanged; entries beyond it are upvals */
    }

    if (e->mode == 9) { f->nparams += f->nupvals; f->nupvals = 0; }
    {   /* return slot(s): the annotation, else the checker's inferred result — as for a named fn */
        tc_sem *fs = (tc_sem *)e->sem;
        tc_sem *rs = e->type ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), e->type)
                   : (fs && fs->kind == TCS_FUNCTION ? fs->elem : NULL);
        if (rs && cg->ngbinds > 0) rs = tc_subst(cg->cc->sem, rs, cg->gbinds, cg->ngbinds);
        if (rs && !e->type && e->mode != 9 && e->mode != 10 &&
            (rs->kind == TCS_ANY || rs->kind == TCS_NAMED || rs->kind == TCS_NEVER)) rs = NULL;
        set_ret_types(cg, f, rs);
        cg->ret_sem = rs;
    }
    if (f->is_coroutine) coro_copy_params(cg);
    if (e->a && tok_up != TC_VREG_NONE) {                        /* reply with the value, return nothing */
        tc_vreg v = lower_expr(cg, e->a);
        if (v != TC_VREG_NONE) {                                  /* none: the body throws, and its owner's end
                                                                   * fails the asker */
            /* how the value crosses (ASK_REPLY C): 0 a scalar, 1 a nullable scalar, 2 an exported
             * object (a string, a process, a shared handle), 3 a channel */
            tc_ir_type vt = expr_irtype(cg, e->a);
            int pre = vt.tag != TC_IRT_PTR ? 0
                    : (vt.u.ptr == TC_IRP_CHANNEL || vt.u.ptr == TC_IRP_SENDER || vt.u.ptr == TC_IRP_RECEIVER) ? 3
                    : (vt.u.ptr == TC_IRP_FFI || vt.u.ptr == TC_IRP_CLOSURE) ? 0 : 2;
            tc_ir_instr *ri = tc_ir_emit(f, TC_IROP_ASK_REPLY); ri->a = tok_up; ri->b = v;
            ri->imm = sem_scalar_nullable(expr_sem(cg, e->a)) ? 1 : pre;
        }
        emit_ret(cg, TC_VREG_NONE);
    }
    else if (e->a && e->mode == 8) { lower_expr(cg, e->a); emit_ret(cg, TC_VREG_NONE); }   /* `=> f(xs)` with f void: posted, no value */
    else if (e->a) lower_return(cg, e->a);
    else if (e->block) { lower_stmt(cg, e->block); emit_fallthrough_ret(cg); }
    else emit_ret(cg, TC_VREG_NONE);

    if (parent->prog) tc_ir_program_add(parent->prog, f);
    *outlen = nl; *ncaps = nc;
    free(cg->snull); free(cg->b01); free(cg->ovr_e); free(cg->ovr_s); free(cg->pre);
    free(cg); idset_free(ids); free(cap_names); free(cap_lens); free(cap_copy); free(cap_exprs);
    return nm;
}

/* Lower a class/impl method to an IR function. `this` is param 0 (ptr<class>) for
 * instance methods; the function is named "<cname>.<dispatch name>" (mangle_method). */
tc_ir_func *lower_method_inst(cg_ctx *parent, tc_decl *cls, tc_method *me,
                                     const char *cname, int clen, tc_gbind *gbinds, int ngbinds) {
    return lower_method_inst_g(parent, cls, me, cname, clen, gbinds, ngbinds, NULL, 0, NULL, 0);
}

/* Lower one class/prototype/impl method body. `gbinds` are the CLASS's type arguments (they
 * shape `this` and substitute the receiver's T); `mbinds` are the METHOD's own generic arguments
 * for a method-level instantiation — they substitute inside the body but
 * never reach the receiver type. `fname` overrides the function name (a method instantiation is
 * "<cname>.<method>$<margs>"); NULL = the plain "<cname>.<dispatch name>" (mangle_method). */
tc_ir_func *lower_method_inst_g(cg_ctx *parent, tc_decl *cls, tc_method *me,
                                       const char *cname, int clen, tc_gbind *gbinds, int ngbinds,
                                       tc_gbind *mbinds, int nmbinds, const char *fname, int fnamelen) {
    cg_ctx cg; memset(&cg, 0, sizeof cg);
    cg.arena = parent->arena; cg.cc = parent->cc; cg.mono = parent->mono; cg.mod = parent->mod; cg.prog = parent->prog;
    const tc_decl *written = parent->impl_bundle && me->lexical_owner && me->lexical_owner->aliased == parent->impl_bundle ? me->lexical_owner : cls;
    cg.ns = written != cls ? written->parent_ns : cls && cls->parent_ns ? cls->parent_ns : parent->ns;
    const char *prev_src = tc_scope_cur_src();
    tc_scope_prefer_src(written ? written->src_path : NULL, cg.mod);
    if (nmbinds > 0) {                                             /* class binds ++ method binds: one substitution for the body */
        tc_gbind *all = (tc_gbind *)tc_arena_alloc(cg.arena, sizeof(tc_gbind) * (size_t)(ngbinds + nmbinds));
        int first = parent->impl_bundle ? nmbinds : 0;
        for (int j = 0; j < ngbinds; j++) all[first + j] = gbinds[j];
        for (int j = 0; j < nmbinds; j++) all[(first ? 0 : ngbinds) + j] = mbinds[j];
        cg.gbinds = all; cg.ngbinds = ngbinds + nmbinds;
    } else { cg.gbinds = gbinds; cg.ngbinds = ngbinds; }          /* generic-class instantiation: T → concrete */
    cg.impl_bundle = parent->impl_bundle; cg.implb = parent->implb; cg.implblens = parent->implblens; cg.nimplb = parent->nimplb;
    cg.this_sem = parent->this_sem;                                /* impl-bundle body: `this` reads as the including class */
    const char *nm; int nl;
    if (fname) { char *b = (char *)tc_arena_alloc(cg.arena, (size_t)fnamelen + 1); memcpy(b, fname, (size_t)fnamelen); b[fnamelen] = '\0'; nm = b; nl = fnamelen; }
    else nm = mangle_method(&cg, cname, clen, me, &nl);          /* "Class.<dispatch name>" — the same rule every call site uses */
    tc_ir_func *f = tc_ir_func_new(cg.arena, nm, nl);
    f->file = tc_scope_cur_src(); f->line = me->line;
    cg.fn = f;

    int np = me->nparams + (me->is_static ? 0 : 1);
    tc_ir_param *ps = (tc_ir_param *)tc_arena_alloc(cg.arena, sizeof(tc_ir_param) * (size_t)(np > 0 ? np : 1));
    int pi = 0;
    if (!me->is_static) {                                          /* `this` = the enclosing class nominal (with its type args) */
        tc_vreg r = tc_ir_new_reg(f);
        ps[pi].name = "this"; ps[pi].namelen = 4;
        if (ngbinds > 0) {
            tc_sem *margs[TC_MAX_GENERICS];
            for (int j = 0; j < ngbinds && j < TC_MAX_GENERICS; j++) margs[j] = gbinds[j].type;
            cg.self_sem = tc_sem_nominal_g(cg.cc->sem, cls, cls->name, cls->namelen, margs, ngbinds > TC_MAX_GENERICS ? TC_MAX_GENERICS : ngbinds);
        } else
            cg.self_sem = tc_sem_nominal(cg.cc->sem, cls, cls->name, cls->namelen);
        tc_type_kind_ast body = cls->aliased ? cls->aliased->kind : TC_T_ERROR;
        if (cls->kind == TC_D_TYPE && cls->aliased && !cg.this_sem && body == TC_T_NAME) {
            int bl; const char *bn = tc_decl_basename(cls, &bl);
            tc_type written; memset(&written, 0, sizeof written);
            written.kind = TC_T_NAME; written.name = bn; written.namelen = bl;
            tc_type *gargs[TC_MAX_GENERICS], gnames[TC_MAX_GENERICS];
            for (int j = 0; j < cls->ngenerics && j < TC_MAX_GENERICS; j++) {
                memset(&gnames[j], 0, sizeof gnames[j]);
                gnames[j].kind = TC_T_NAME; gnames[j].name = cls->generics[j].name; gnames[j].namelen = cls->generics[j].namelen;
                gargs[j] = &gnames[j];
            }
            written.gargs = cls->ngenerics > 0 ? gargs : NULL; written.ngargs = cls->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : cls->ngenerics;
            tc_sem *named = cg_decl_type(&cg, cls, &written);
            if (named && cg.ngbinds > 0) named = tc_subst(cg.cc->sem, named, cg.gbinds, cg.ngbinds);
            if (named) { cg.this_sem = named; cg.self_sem = named; }
        }
        ps[pi].type = tc_codegen_irtype(cg.self_sem);
        cg_bind(&cg, "this", 4, r); pi++;
    }
    for (int i = 0; i < me->nparams; i++) {
        tc_vreg r = tc_ir_new_reg(f);
        ps[pi].name = me->params[i].name; ps[pi].namelen = me->params[i].namelen;
        tc_sem *psem;
        if (me->is_static && me->params[i].sem) {
            psem = (tc_sem *)me->params[i].sem;
            if (nmbinds > 0) psem = tc_subst(cg.cc->sem, psem, mbinds, nmbinds);
        } else {
            psem = me->params[i].type ? cg_decl_type(&cg, me->lexical_owner, me->params[i].type) : NULL;
            if (psem && cg.ngbinds > 0) psem = tc_subst(cg.cc->sem, psem, cg.gbinds, cg.ngbinds);
        }
        ps[pi].type = psem ? tc_codegen_irtype(psem) : tc_ir_void_t();
        if (me->params[i].name) cg_bind(&cg, me->params[i].name, me->params[i].namelen, r);
        /* A nullable-scalar param carries a BNT null bit — exactly as in lower_fn_inst.
         * Without this every observation site inside a METHOD (field store, call arg,
         * return) treated the param as known-non-null and emitted the _NN_ variant,
         * silently dropping null (`fn init(v: int?) { this.v = v }`
         * stored 0 instead of null). */
        if (sem_scalar_nullable(psem)) { cg_mark_snull(&cg, r); f->has_bnt = 1; }
        pi++;
    }
    f->params = ps; f->nparams = np;

    {   /* return slot(s): the annotation, else the checker's inferred return — one rule */
        method_ctx smc = { NULL, 0, mbinds, nmbinds };
        tc_sem *rs = method_ret_sem_at(&cg, me, me->is_static ? &smc : NULL);
        set_ret_types(&cg, f, rs);
        cg.ret_sem = rs;                 /* expected type for `return <literal>` */
    }

    int nargs = written == cls ? cg.ngbinds : nmbinds;
    const tc_method *body = cg_checked_method(&cg, written, me, cg.gbinds, nargs);
    if (body && body->body_expr) lower_return(&cg, body->body_expr);
    else if (body) { lower_stmt(&cg, body->body_block); emit_fallthrough_ret(&cg); }  /* fall-off terminator (skipped when the body already returned) */
    free(cg.snull); free(cg.b01); free(cg.ovr_e); free(cg.ovr_s); free(cg.pre);
    tc_scope_prefer_src(prev_src, cg.mod);
    return f;
}
