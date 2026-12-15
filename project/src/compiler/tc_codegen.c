/**
 * tc_codegen.c - AST → IR lowering: the module driver. See tc_codegen.h / tc_cg.h.
 *
 * Whole-program setup (method coloring, interface→implementation dispatch aliases, globals),
 * the per-declaration lowering jobs (parallel, byte-identical to serial), the monomorphization drain and
 * the IR passes; plus the sem → IR type collapse (tc_codegen_irtype, public API). The lowering itself
 * lives in the tc_cg_*.c modules.
 */
#include "tc_cg.h"
#include "tc_color.h"
#include "tc_chk.h"
#include "tc_pool.h"

#define MT_MIN_PARALLEL_JOBS 16   /* below this, thread spawn/join overhead exceeds the lowering work → stay serial */

/* Slot budget for method colouring: the loader reads numMethodSlots as u16. Named once so the
 * limit passed to tc_color_assign and the limit the diagnostic reports back cannot drift apart. */
#define TC_MAX_COLOR_SLOTS 65535

/* One lowering job: a top-level fn (method<0) or a class method (method = index into the class). */
typedef struct { tc_decl *decl; int method; tc_decl *impl; tc_decl *ns; } cg_job;   /* impl set → method indexes impl's bundle, lowered for decl */
typedef struct {
    cg_ctx        *root;      /* template: cc / mono / mod (read shared; mono self-locks) */
    const tc_ir_program *prog;/* real program — for read-only method-coloring (mnames), shared into each fragment */
    cg_job        *jobs;
    tc_arena      *jarenas;   /* per-job arena (holds that job's function IR) */
    tc_ir_program *frags;     /* per-job program fragment (main fn + any lifted lambdas, in job order) */
} cg_par;

/* ---- method table entries beyond a class's own function names ----------
 * A function is named once, by its first name and its declared parameter types (method_key). The
 * class answers to another name of the method (`fn get | at`) through an entry collected before
 * lowering; the entries for bound dispatch keys are added after the last instance (cg_bind_dispatch). */
typedef struct { const char *cls; int clslen; const char *ikey; int ikeylen; const char *ckey; int ckeylen; } malias;

/* ---- semantic-type → IR-type collapse --- */
static tc_ir_type nominal_irtype(tc_sem *t) {
    const void *d = t->decl;
    if (d == &tc_b_process)   return tc_ir_ptr_t(TC_IRP_PROCESS);
    if (d == &tc_b_channel)   return tc_ir_ptr_t(TC_IRP_CHANNEL);
    if (d == &tc_b_sender)    return tc_ir_ptr_t(TC_IRP_SENDER);
    if (d == &tc_b_receiver)  return tc_ir_ptr_t(TC_IRP_RECEIVER);
    if (d == &tc_b_inbox)     return tc_ir_ptr_t(TC_IRP_RECEIVER);   /* the same channel, received from its ring */
    if (d == &tc_b_coroutine) return tc_ir_ptr_t(TC_IRP_COROUTINE);
    const tc_decl *dd = (const tc_decl *)d;
    if (dd && dd->kind == TC_D_TYPE && dd->aliased) {
        switch (dd->aliased->kind) {
            case TC_T_CLASS:     return tc_ir_ptr_t(TC_IRP_CLASS);
            case TC_T_VARIANT:   return tc_ir_ptr_t(TC_IRP_VARIANT);
            case TC_T_INTERFACE: return tc_ir_ptr_t(TC_IRP_INTERFACE);
            case TC_T_ENUM:      return tc_ir_scalar_t(tc_enum_signed(dd->aliased) ? TC_IRS_I64 : TC_IRS_U64);   /* enums encode to integers */
            case TC_T_STRENUM:   return tc_ir_ptr_t(TC_IRP_STRING);
            case TC_T_OPAQUE:    return dd->aliased->is_ptr ? tc_ir_ptr_t(TC_IRP_FFI) : tc_ir_scalar_t(TC_IRS_U64);
            default: break;
        }
    }
    return tc_ir_ptr_t(TC_IRP_STRUCT);
}

/* `A & B`: an object whenever every member is a class or an interface, so a type test on the
 * value tests the object's class; a join with a struct member is a struct. */
static tc_ir_type join_irtype(tc_sem *t) {
    for (int i = 0; i < t->nmembers; i++) {
        tc_sem *m = t->members[i];
        if (m->kind == TCS_NULLABLE) m = m->elem;
        if (m->kind != TCS_NOMINAL) return tc_ir_ptr_t(TC_IRP_STRUCT);
        tc_ir_type it = nominal_irtype(m);
        if (it.tag != TC_IRT_PTR || (it.u.ptr != TC_IRP_CLASS && it.u.ptr != TC_IRP_INTERFACE)) return tc_ir_ptr_t(TC_IRP_STRUCT);
    }
    return t->nmembers > 0 ? tc_ir_ptr_t(TC_IRP_INTERFACE) : tc_ir_ptr_t(TC_IRP_STRUCT);
}

tc_ir_type tc_codegen_irtype(tc_sem *t) {
    if (!t) return tc_ir_void_t();
    switch (t->kind) {
        case TCS_INT:      return tc_ir_scalar_t(TC_IRS_I64);
        case TCS_UINT:     return tc_ir_scalar_t(TC_IRS_U64);
        case TCS_BYTE:     return tc_ir_scalar_t(TC_IRS_U8);
        case TCS_F32:      return tc_ir_scalar_t(TC_IRS_F32);
        case TCS_F64:      return tc_ir_scalar_t(TC_IRS_F64);
        case TCS_BOOL:     return tc_ir_scalar_t(TC_IRS_BOOL);
        case TCS_STRING:   return tc_ir_ptr_t(TC_IRP_STRING);
        case TCS_NULLABLE: return tc_codegen_irtype(t->elem);     /* nullability erased to a side-channel */
        case TCS_ARRAY:    return tc_ir_ptr_t(TC_IRP_ARRAY);
        case TCS_TUPLE:    return tc_ir_void_t();                 /* tuples: multi-value returns only */
        case TCS_STRUCT:   return tc_ir_ptr_t(TC_IRP_STRUCT);
        case TCS_FUNCTION: return tc_ir_ptr_t(TC_IRP_CLOSURE);    /* all callables are closures */
        case TCS_VOID: case TCS_NEVER: return tc_ir_void_t();
        case TCS_NAMED:    return tc_ir_ptr_t(TC_IRP_STRUCT);     /* generics erase to pointers at runtime */
        case TCS_NOMINAL:  return nominal_irtype(t);
        case TCS_JOIN:     return join_irtype(t);
        default:           return tc_ir_ptr_t(TC_IRP_STRUCT);    /* null/any/union → conservative ptr */
    }
}

static int params_equal_at(cg_ctx *cg, const tc_method *hm, tc_gbind *hb, int nhb, const tc_method *bm, tc_gbind *ib, int nib) {
    if (hm->nparams != bm->nparams) return 0;
    for (int i = 0; i < hm->nparams; i++) {
        tc_sem *th = hm->params[i].type ? cg_decl_type(cg, hm->lexical_owner, hm->params[i].type) : NULL;
        tc_sem *tb = bm->params[i].type ? cg_decl_type(cg, bm->lexical_owner, bm->params[i].type) : NULL;
        if (th && nhb > 0) th = tc_subst(cg->cc->sem, th, hb, nhb);
        if (tb && nib > 0) tb = tc_subst(cg->cc->sem, tb, ib, nib);
        if (th != tb && !(th && tb && same_type_ctx(cg->cc, th, tb))) return 0;
    }
    return 1;
}

static int methods_equal_at(cg_ctx *cg, const tc_method *hm, tc_gbind *hb, int nhb, const tc_method *bm, tc_gbind *ib, int nib) {
    if (hm->namelen != bm->namelen || memcmp(hm->name, bm->name, (size_t)bm->namelen) != 0) return 0;
    return params_equal_at(cg, hm, hb, nhb, bm, ib, nib);
}

static int impl_method_shadowed(cg_ctx *cg, const tc_decl *host, tc_gbind *hb, int nhb, tc_gbind *ib, int nib, const tc_method *bm) {
    for (int q = 0; q < host->aliased->nmethods; q++)
        if (methods_equal_at(cg, &host->aliased->methods[q], hb, nhb, bm, ib, nib)) return 1;
    return 0;
}

/* One lowering job per non-generic method of class `d` — its own methods, then the methods of the
 * `impl X(...)` bundles it reuses (as <Class>.<m>, unless the class overrides the SIGNATURE). `ns` is
 * the namespace the class is declared in (NULL at module level): its bodies resolve siblings there. */
static void add_class_jobs(cg_job **jobs, int *njobs, int *jcap, cg_ctx *root, tc_decl *d, tc_decl *ns) {
#define PUSH_JOB(D, K, I) do { \
        if (*njobs == *jcap) { *jcap = *jcap ? *jcap * 2 : 16; *jobs = realloc(*jobs, sizeof(cg_job) * (size_t)*jcap); } \
        (*jobs)[*njobs].decl = (D); (*jobs)[*njobs].method = (K); (*jobs)[*njobs].impl = (I); (*jobs)[*njobs].ns = ns; (*njobs)++; } while (0)
    int statics = d->ngenerics > 0;
    for (int k = 0; k < d->aliased->nmethods; k++) {
        if (d->aliased->methods[k].ngenerics > 0) continue;   /* METHOD-level generic: no erased base body — instantiated on demand (§6) */
        if (statics && !d->aliased->methods[k].is_static) continue;
        PUSH_JOB(d, k, NULL);
    }
    for (int s = 0; s < d->aliased->nsupers; s++) {           /* reused `impl X(...)` bundles → lower X's methods as <Class>.<m> */
        tc_decl *idl = impl_decl_of(root, d, d->aliased->supers[s]);
        if (!idl) continue;
        tc_gbind ib[TC_MAX_GENERICS];
        int nib = impl_adoption_binds(root, d, idl, NULL, 0, ib, TC_MAX_GENERICS);
        for (int k = 0; k < idl->aliased->nmethods; k++) {
            tc_method *bm = &idl->aliased->methods[k];
            if (bm->ngenerics > 0) continue;                  /* a bundle's generic method is not instantiated (reference: same); a call reports */
            if (statics && !bm->is_static) continue;
            if (impl_method_shadowed(root, d, NULL, 0, ib, nib, bm)) continue;
            PUSH_JOB(d, k, idl);
        }
    }
#undef PUSH_JOB
}

/* every non-generic fn in a namespace tree becomes a job (types were hoisted to module level by the parser) */
static void add_namespace_fn_jobs(cg_job **jobs, int *njobs, int *jcap, tc_decl *ns) {
    for (int k = 0; k < ns->nsubdecls; k++) {
        tc_decl *sd = ns->subdecls[k];
        if (!sd) continue;
        if (sd->kind == TC_D_NAMESPACE) { add_namespace_fn_jobs(jobs, njobs, jcap, sd); continue; }
        if (sd->kind != TC_D_FN || !sd->name || sd->ngenerics != 0) continue;
        if (*njobs == *jcap) { *jcap = *jcap ? *jcap * 2 : 16; *jobs = realloc(*jobs, sizeof(cg_job) * (size_t)*jcap); }
        (*jobs)[*njobs].decl = sd; (*jobs)[*njobs].method = -1; (*jobs)[*njobs].impl = NULL; (*jobs)[*njobs].ns = ns; (*njobs)++;
    }
}

/* Lower one job into its own arena + fragment. No shared mutation except the (self-locked) mono
 * registry and the (self-locked) type intern table — so this runs safely on any worker thread. */
static void cg_lower_job(void *vp, int j) {
    cg_par *pc = (cg_par *)vp;
    tc_ir_program *frag = &pc->frags[j];
    tc_ir_program_init(frag, &pc->jarenas[j]);
    frag->mnames = pc->prog->mnames;                  /* share the read-only whole-program method coloring */
    frag->mnamelens = pc->prog->mnamelens;
    frag->nmnames = pc->prog->nmnames;
    frag->mslots = pc->prog->mslots;                  /* the colored slot maps, shared read-only */
    frag->num_method_slots = pc->prog->num_method_slots;
    frag->ovl_names = pc->prog->ovl_names; frag->ovl_lens = pc->prog->ovl_lens; frag->novl = pc->prog->novl;   /* overloaded method names */
    frag->ctor_keys = pc->prog->ctor_keys; frag->ctor_keylens = pc->prog->ctor_keylens;   /* constructor identities, shared read-only */
    frag->nctor_keys = pc->prog->nctor_keys;
    frag->globals = pc->prog->globals; frag->nglobals = pc->prog->nglobals;
    cg_ctx parent; memset(&parent, 0, sizeof parent);
    parent.arena = &pc->jarenas[j];
    parent.cc = pc->root->cc; parent.mono = pc->root->mono; parent.mod = pc->root->mod;
    parent.prog = frag;                               /* lambdas append to the per-job fragment */
    cg_job *job = &pc->jobs[j];
    parent.ns = job->ns;
    tc_ir_func *f;
    tc_decl *named = job->decl->kind == TC_D_PROTOTYPE ? proto_target(&parent, job->decl) : job->decl;
    int tnl = job->decl->namelen; const char *tn = named && named->kind == TC_D_TYPE ? type_ir_name(named, &tnl) : job->decl->name;
    if (job->method < 0) f = lower_fn(&parent, job->decl);   /* (a namespace fn's dotted name comes from fn_ir_name) */
    else if (job->impl) {                             /* reused impl-bundle method, lowered for the including class */
        parent.this_sem = tc_sem_nominal(parent.cc->sem, job->decl, job->decl->name, job->decl->namelen);
        set_impl_binding(&parent, job->decl, job->impl);   /* bundle attr names → host field names */
        tc_gbind *ib = (tc_gbind *)tc_arena_alloc(parent.arena, sizeof(tc_gbind) * TC_MAX_GENERICS);
        int nib = impl_adoption_binds(&parent, job->decl, job->impl, NULL, 0, ib, TC_MAX_GENERICS);
        f = lower_method_inst_g(&parent, job->decl, &job->impl->aliased->methods[job->method], tn, tnl, NULL, 0, ib, nib, NULL, 0);
    }
    else if (job->decl->kind == TC_D_PROTOTYPE)       /* named-struct prototype method: `this` = the TARGET type */
        f = lower_method_inst(&parent, named ? named : job->decl, &job->decl->methods[job->method], tn, tnl, NULL, 0);
    else
        f = lower_method_inst(&parent, job->decl, &job->decl->aliased->methods[job->method], tn, tnl, NULL, 0);
    tc_ir_program_add(frag, f);                       /* main fn after its lambdas → stable per-job order */
}

static void alias_add(tc_decl *cls, malias **al, int *n, int *cap, const char *ikey, int ikl, const char *ckey, int ckl) {
    if (ikl == ckl && memcmp(ikey, ckey, (size_t)ikl) == 0) return;
    int cnl; const char *cn = type_ir_name(cls, &cnl);
    for (int z = 0; z < *n; z++)
        if ((*al)[z].clslen == cnl && memcmp((*al)[z].cls, cn, (size_t)cnl) == 0 &&
            (*al)[z].ikeylen == ikl && memcmp((*al)[z].ikey, ikey, (size_t)ikl) == 0) return;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 8; *al = realloc(*al, sizeof(malias) * (size_t)*cap); }
    (*al)[*n].cls = cn; (*al)[*n].clslen = cnl;
    (*al)[*n].ikey = ikey; (*al)[*n].ikeylen = ikl; (*al)[*n].ckey = ckey; (*al)[*n].ckeylen = ckl; (*n)++;
}

/* A method declared under several names (`fn get | at`) is lowered once, under its first name; the
 * class answers to every other name through an alias entry, whichever interface asks for it. */
static void collect_name_aliases(cg_ctx *cg, tc_decl *cls, const tc_method *me, malias **al, int *n, int *cap) {
    if (me->nalts <= 0 || me->is_static || me->ngenerics > 0) return;
    int ckl; const char *ckey = method_key(cg, me, &ckl);
    for (int x = 0; x < me->nalts; x++) {
        tc_method as = *me;
        as.name = me->alts[x].name; as.namelen = me->alts[x].namelen;
        int ikl; const char *ikey = method_key(cg, &as, &ikl);
        alias_add(cls, al, n, cap, ikey, ikl, ckey, ckl);
    }
}

/* the other-name entries of class `cls`; returns how many were appended */
static int collect_class_aliases(cg_ctx *cg, tc_decl *cls, malias **al, int *n, int *cap) {
    int before = *n;
    for (int q = 0; q < cls->aliased->nmethods; q++)
        collect_name_aliases(cg, cls, &cls->aliased->methods[q], al, n, cap);
    for (int sp = 0; sp < cls->aliased->nsupers; sp++) {
        tc_decl *idl = impl_decl_of(cg, cls, cls->aliased->supers[sp]);
        if (!idl || !idl->aliased) continue;
        tc_gbind ab[TC_MAX_GENERICS];
        int nab = impl_adoption_binds(cg, cls, idl, NULL, 0, ab, TC_MAX_GENERICS);
        for (int q = 0; q < idl->aliased->nmethods; q++) {
            const tc_method *bm = &idl->aliased->methods[q];
            if (impl_method_shadowed(cg, cls, NULL, 0, ab, nab, bm)) continue;
            collect_name_aliases(cg, cls, bm, al, n, cap);
        }
    }
    return *n - before;
}

/* These two were GNU statement-expression macros, which MSVC has no equivalent
   for. They are functions now; the macros just below each definition site keep
   every call site spelled as it was. The two are kept separate rather than
   merged because one is a pure lookup and the other interns. */
/* Lookup, or append and return the new id. Takes the vectors by pointer
   because it reallocs them. */
static int tc_cg_mname_id(const char ***names, int **lens, int *n, int *cap,
                          const char *nm, int nl) {
    for (int j = 0; j < *n; j++)
        if ((*lens)[j] == nl && memcmp((*names)[j], nm, (size_t)nl) == 0) return j;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *names = realloc(*names, sizeof(char *) * (size_t)*cap);
        *lens  = realloc(*lens,  sizeof(int)   * (size_t)*cap);
    }
    (*names)[*n] = nm;
    (*lens)[*n]  = nl;
    return (*n)++;
}

/* `Name(p1,p2)`: a constructor's identity key, from its name and payload names. Written into `buf`
 * (truncated at `cap`), returns the length. */
int tc_cg_ctor_key(const tc_vctor *ct, char *buf, int cap) {
    int n = 0;
    #define PUT(s, l) do { int l_ = (l); if (l_ > cap - 1 - n) l_ = cap - 1 - n; if (l_ > 0) { memcpy(buf + n, (s), (size_t)l_); n += l_; } } while (0)
    PUT(ct->name, ct->namelen);
    PUT("(", 1);
    for (int i = 0; i < ct->nparams; i++) {
        if (i) PUT(",", 1);
        if (ct->params[i].name) PUT(ct->params[i].name, ct->params[i].namelen);
    }
    PUT(")", 1);
    #undef PUT
    buf[n] = 0;
    return n;
}

/* Number every variant constructor of the program by its identity key, in canonical order, so a
 * constructor's tag is the same whichever variant declares it and wherever it is declared. */
static void cg_number_ctors(cg_ctx *root) {
    tc_ir_program *p = root->prog; tc_module *m = root->mod; tc_arena *a = root->arena;
    const char **keys = NULL; int *lens = NULL, n = 0, cap = 0;
    for (int di = 0; di < m->ndecls; di++) {
        tc_decl *d = m->decls[di];
        if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_VARIANT) continue;
        for (int k = 0; k < d->aliased->nctors; k++) {
            char buf[512];
            int l = tc_cg_ctor_key(&d->aliased->ctors[k], buf, sizeof buf);
            int seen = 0;
            for (int j = 0; j < n && !seen; j++) seen = lens[j] == l && memcmp(keys[j], buf, (size_t)l) == 0;
            if (seen) continue;
            char *s = (char *)tc_arena_alloc(a, (size_t)l + 1);
            memcpy(s, buf, (size_t)l + 1);
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                keys = realloc(keys, sizeof(char *) * (size_t)cap);
                lens = realloc(lens, sizeof(int) * (size_t)cap);
            }
            keys[n] = s; lens[n] = l; n++;
        }
    }
    for (int i = 1; i < n; i++)                             /* canonical order → tags independent of declaration order */
        for (int j = i; j > 0; j--) {
            int a1 = lens[j - 1] < lens[j] ? lens[j - 1] : lens[j];
            int c = memcmp(keys[j - 1], keys[j], (size_t)a1);
            if (c < 0 || (c == 0 && lens[j - 1] <= lens[j])) break;
            const char *tn = keys[j - 1]; keys[j - 1] = keys[j]; keys[j] = tn;
            int tl = lens[j - 1]; lens[j - 1] = lens[j]; lens[j] = tl;
        }
    const char **pk = n > 0 ? (const char **)tc_arena_alloc(a, sizeof(char *) * (size_t)n) : NULL;
    int *pl = n > 0 ? (int *)tc_arena_alloc(a, sizeof(int) * (size_t)n) : NULL;
    for (int i = 0; i < n; i++) { pk[i] = keys[i]; pl[i] = lens[i]; }
    free(keys); free(lens);
    p->ctor_keys = pk; p->ctor_keylens = pl; p->nctor_keys = n;
}

/* Whole-program method coloring. Two passes: intern every class/interface method NAME into
 * a dense id, recording each type's id-set as one SHAPE; then color those shapes, so names
 * that never coexist in a type share a vtable slot (tc_color.c). Interfaces contribute
 * shapes of their own: a class satisfying one carries all of its methods at once, and an
 * interface assembled from several impl bundles need not match any single class. */
typedef struct { int *ids; int *off, *len; const tc_decl **decl; int n; } cg_shapes;

static int cg_color_methods(cg_ctx *root, cg_shapes *kept) {
    tc_ir_program *p = root->prog; tc_module *m = root->mod; tc_arena *a = root->arena; tc_check *cc = root->cc;
    int over = 0;                  /* >u16 slots: hard error after funcs exist (mirrors nglobals_over) */
        const char **names = NULL; int *lens = NULL, n = 0, cap = 0;
        int *shape_ids = NULL, shape_cap = 0, shape_n = 0;      /* concatenated per-type id runs */
        int *shape_off = NULL, *shape_len = NULL, nshapes = 0, shapes_cap = 0;
        const tc_decl **shape_decl = NULL;
        #define MNAME_ID(nm, nl) tc_cg_mname_id(&names, &lens, &n, &cap, (nm), (nl))
        #define SHAPE_PUSH(id) do { if (shape_n == shape_cap) { shape_cap = shape_cap ? shape_cap * 2 : 64; \
            shape_ids = realloc(shape_ids, sizeof(int) * (size_t)shape_cap); } shape_ids[shape_n++] = (id); } while (0)
        #define SHAPE_OPEN() int shape_start_ = shape_n
        #define SHAPE_CLOSE() do { if (shape_n > shape_start_) { \
            if (nshapes == shapes_cap) { shapes_cap = shapes_cap ? shapes_cap * 2 : 16; \
                shape_off = realloc(shape_off, sizeof(int) * (size_t)shapes_cap); \
                shape_len = realloc(shape_len, sizeof(int) * (size_t)shapes_cap); \
                shape_decl = realloc(shape_decl, sizeof(tc_decl *) * (size_t)shapes_cap); } \
            shape_off[nshapes] = shape_start_; shape_len[nshapes] = shape_n - shape_start_; shape_decl[nshapes] = d; nshapes++; } } while (0)
        {   /* OVERLOADED names first (whole-program): a name one class / interface / impl / prototype
             * declares more than once dispatches under `name@sig`, everywhere — see method_key */
            const char **on = NULL; int *ol = NULL, non = 0, ocap = 0;
            for (int i = 0; i < m->ndecls; i++) {
                tc_decl *d = m->decls[i];
                if (!d) continue;
                tc_method *ms = NULL; int nms = 0;
                if (d->kind == TC_D_TYPE && d->aliased && (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_INTERFACE || d->aliased->kind == TC_T_IMPL))
                    { ms = d->aliased->methods; nms = d->aliased->nmethods; }
                else if (d->kind == TC_D_PROTOTYPE) { ms = d->methods; nms = d->nmethods; }
                for (int k = 0; k < nms; k++)
                    for (int x = -1; x < ms[k].nalts; x++) {      /* every name the method answers to */
                        const char *xn = x < 0 ? ms[k].name : ms[k].alts[x].name; int xl = x < 0 ? ms[k].namelen : ms[k].alts[x].namelen;
                        for (int q = 0; q < k; q++)
                            if (tc_method_answers_to(&ms[q], xn, xl)) {
                                int seen = 0;
                                for (int z = 0; z < non; z++) if (ol[z] == xl && memcmp(on[z], xn, (size_t)xl) == 0) { seen = 1; break; }
                                if (!seen) { if (non == ocap) { ocap = ocap ? ocap * 2 : 8; on = realloc(on, sizeof(char *) * (size_t)ocap); ol = realloc(ol, sizeof(int) * (size_t)ocap); }
                                             on[non] = xn; ol[non] = xl; non++; }
                                break;
                            }
                    }
            }
            #define OVL_NOTE_N(N, L) do { int seen_ = 0; \
                for (int z = 0; z < non; z++) if (ol[z] == (L) && memcmp(on[z], (N), (size_t)(L)) == 0) { seen_ = 1; break; } \
                if (!seen_) { if (non == ocap) { ocap = ocap ? ocap * 2 : 8; on = realloc(on, sizeof(char *) * (size_t)ocap); ol = realloc(ol, sizeof(int) * (size_t)ocap); } \
                              on[non] = (N); ol[non] = (L); non++; } } while (0)
            #define OVL_SHARED(A, B) do { for (int x_ = -1; x_ < (B)->nalts; x_++) { \
                const char *xn_ = x_ < 0 ? (B)->name : (B)->alts[x_].name; int xl_ = x_ < 0 ? (B)->namelen : (B)->alts[x_].namelen; \
                if (tc_method_answers_to((A), xn_, xl_)) OVL_NOTE_N(xn_, xl_); } } while (0)
            for (int i = 0; i < m->ndecls; i++) {
                tc_decl *d = m->decls[i];
                if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_CLASS) continue;
                const char *src0 = tc_scope_cur_src(); const tc_module *mod0 = tc_scope_cur_module();
                tc_scope_prefer_src(d->src_path, m);
                for (int s = 0; s < d->aliased->nsupers; s++) {
                    tc_decl *idl = impl_decl_of(root, d, d->aliased->supers[s]);
                    if (!idl || !idl->aliased) continue;
                    tc_gbind ib[TC_MAX_GENERICS];
                    int nib = impl_adoption_binds(root, d, idl, NULL, 0, ib, TC_MAX_GENERICS);
                    for (int k = 0; k < idl->aliased->nmethods; k++) {
                        tc_method *bm = &idl->aliased->methods[k];
                        for (int q = 0; q < d->aliased->nmethods; q++) {
                            tc_method *hm = &d->aliased->methods[q];
                            if (!params_equal_at(root, hm, NULL, 0, bm, ib, nib)) OVL_SHARED(hm, bm);
                        }
                        for (int s2 = 0; s2 < s; s2++) {
                            tc_decl *jdl = impl_decl_of(root, d, d->aliased->supers[s2]);
                            if (!jdl || !jdl->aliased || jdl == idl) continue;
                            tc_gbind jb[TC_MAX_GENERICS];
                            int njb = impl_adoption_binds(root, d, jdl, NULL, 0, jb, TC_MAX_GENERICS);
                            for (int q = 0; q < jdl->aliased->nmethods; q++) {
                                tc_method *om = &jdl->aliased->methods[q];
                                if (!params_equal_at(root, om, jb, njb, bm, ib, nib)) OVL_SHARED(om, bm);
                            }
                        }
                    }
                }
                tc_scope_prefer_src(src0, mod0);
            }
            #undef OVL_SHARED
            #undef OVL_NOTE_N
            p->ovl_names = (const char **)tc_arena_alloc(a, sizeof(char *) * (size_t)(non > 0 ? non : 1));
            p->ovl_lens = (int *)tc_arena_alloc(a, sizeof(int) * (size_t)(non > 0 ? non : 1));
            for (int z = 0; z < non; z++) { p->ovl_names[z] = on[z]; p->ovl_lens[z] = ol[z]; }
            p->novl = non;
            free(on); free(ol);
        }
        malias *al = NULL; int nalias = 0, alcap = 0;
        for (int i = 0; i < m->ndecls; i++) {
            tc_decl *d = m->decls[i];
            if (!d || d->kind != TC_D_TYPE || !d->aliased) continue;
            int isclass = d->aliased->kind == TC_T_CLASS, isiface = d->aliased->kind == TC_T_INTERFACE;
            if (!isclass && !isiface) continue;
            SHAPE_OPEN();
            for (int k = 0; k < d->aliased->nmethods; k++) {
                int kl; const char *key = method_key_r(p, a, cc, &d->aliased->methods[k], &kl);   /* dispatch names, not bare names */
                SHAPE_PUSH(MNAME_ID(key, kl));
            }
            if (isclass) for (int sp = 0; sp < d->aliased->nsupers; sp++) {   /* impl-bundle methods this class surfaces */
                tc_decl *idl = impl_decl_of(root, d, d->aliased->supers[sp]);
                if (!idl || !idl->aliased) continue;
                for (int k = 0; k < idl->aliased->nmethods; k++) {
                    int kl; const char *key = method_key_r(p, a, cc, &idl->aliased->methods[k], &kl);
                    SHAPE_PUSH(MNAME_ID(key, kl));
                }
            }
            if (isclass) {                                        /* the other names of its methods */
                int nal = collect_class_aliases(root, d, &al, &nalias, &alcap);
                for (int z = nalias - nal; z < nalias; z++) SHAPE_PUSH(MNAME_ID(al[z].ikey, al[z].ikeylen));
            }
            SHAPE_CLOSE();
        }
        p->mnames = (const char **)tc_arena_alloc(a, sizeof(char *) * (size_t)(n > 0 ? n : 1));
        p->mnamelens = (int *)tc_arena_alloc(a, sizeof(int) * (size_t)(n > 0 ? n : 1));
        for (int i = 0; i < n; i++) { p->mnames[i] = names[i]; p->mnamelens[i] = lens[i]; }
        p->nmnames = n;
        if (nalias > 0) {
            p->maliases = tc_arena_alloc(a, sizeof(*p->maliases) * (size_t)nalias);
            for (int i = 0; i < nalias; i++) { p->maliases[i].cls = al[i].cls; p->maliases[i].clslen = al[i].clslen;
                p->maliases[i].ikey = al[i].ikey; p->maliases[i].ikeylen = al[i].ikeylen; p->maliases[i].ckey = al[i].ckey; p->maliases[i].ckeylen = al[i].ckeylen; p->maliases[i].exact = 0; }
            p->nmaliases = nalias;
        }
        free(al);

        tc_color_shape *csh = nshapes ? (tc_color_shape *)malloc(sizeof(tc_color_shape) * (size_t)nshapes) : NULL;
        for (int i = 0; i < nshapes; i++) { csh[i].ids = shape_ids + shape_off[i]; csh[i].nids = shape_len[i]; }
        tc_coloring col;
        if (tc_color_assign(a, csh, nshapes, n, TC_MAX_COLOR_SLOTS, &col) != 0 && n > 0) {
            /* Report AND block. A method left
             * at slot -1 has no vtable entry, so emitting past this produces a
             * class whose dispatch table the loader cannot build. */
            if (col.nslots > TC_MAX_COLOR_SLOTS)
                tc_diag_print(TC_RULE_TCE900, "method coloring needs %d slots, over the %d the bytecode can encode\n",
                        col.nslots, TC_MAX_COLOR_SLOTS);
            else
                tc_diag_print(TC_RULE_TCE900, "method coloring failed to allocate (%d name(s), %d shape(s))\n", n, nshapes);
            over = 1;
        }
        p->mslots = col.slot;
        p->num_method_slots = col.nslots;
        if (getenv("TYPEC_DEBUG_COLOR"))
            fprintf(stderr, "[color] methods: %d name(s), %d shape(s) -> %d slot(s)\n", n, nshapes, col.nslots);
        kept->ids = shape_ids; kept->off = shape_off; kept->len = shape_len; kept->decl = shape_decl; kept->n = nshapes;
        free(csh); free(names); free(lens);
        #undef MNAME_ID
        #undef SHAPE_PUSH
        #undef SHAPE_OPEN
        #undef SHAPE_CLOSE
    return over;
}

/* Phase 3 of tc_codegen_module: module-level globals → VM global slots. Returns the number of slots past u16 (a hard error once funcs exist). */
/* module-level `let const` globals → VM global slots. Pointer-typed slots FIRST
 * (the VM GC roots globals by pointer-prefix, loader enforces the order). Every slot carries
 * the DECLARATION it holds (tc_ir_global.decl): reads resolve by identity, so two files' same-name
 * `local let const K` and a namespace's `K` are distinct slots (multifile_per_file_scope). */
static int cg_lower_globals(cg_ctx *root) {
    tc_ir_program *p = root->prog; tc_module *m = root->mod; tc_arena *a = root->arena; tc_check *cc = root->cc;
int nglobals_over = 0;             /* >u16 slots: hard error after funcs exist (never a silent cap) */
        tc_ir_global *tmp = NULL; int ng = 0, ngcap = 0;
        #define G_GROW() do { if (ng == ngcap) { ngcap = ngcap ? ngcap * 2 : 64; \
            tmp = realloc(tmp, sizeof(tc_ir_global) * (size_t)ngcap); } } while (0)
        #define G_ADD(NAME, NLEN, TYPE, INIT, DECL, ORDER, NS, ANN) do { G_GROW(); tmp[ng].name = (NAME); tmp[ng].namelen = (NLEN); \
            tmp[ng].type = (TYPE); tmp[ng].init = (INIT); tmp[ng].decl = (DECL); tmp[ng].order = (ORDER); \
            tmp[ng].src = d->src_path; tmp[ng].ns = (NS); tmp[ng].dsource = NULL; tmp[ng].snull = 0; tmp[ng].annotation = (ANN); ng++; } while (0)
        /* a nullable scalar: its presence slot follows it, zero (null) until stored */
        #define G_PRESENCE(SEM) do { if ((SEM) && sem_scalar_nullable(SEM)) { tmp[ng - 1].snull = 1; \
            G_ADD("", 0, tc_ir_scalar_t(TC_IRS_I64), NULL, NULL, 0, NULL, NULL); } } while (0)
        /* a class's static attrs → "C.field" globals (a namespaced class is already dotted) */
        #define G_STATICS(CLS) do { tc_decl *c_ = (CLS); \
            for (int k_ = 0; k_ < c_->aliased->nattrs; k_++) { \
                tc_attr *at = &c_->aliased->attrs[k_]; \
                if (!at->is_static) continue; \
                tc_scope *home_ = tc_scope_decl_home(a, cc->scope, cc->scope, c_); \
                tc_sem *asem = at->type ? tc_lower_type_scoped(cc->sem, home_, at->type) : (tc_sem *)at->sem_type; \
                tc_ir_type gt = asem ? tc_codegen_irtype(asem) : tc_ir_scalar_t(TC_IRS_I64); \
                int isptr = gt.tag == TC_IRT_PTR; \
                if ((pass == 0) != isptr) continue; \
                int gl = c_->namelen + 1 + at->namelen; \
                char *gn = (char *)tc_arena_alloc(a, (size_t)gl + 1); \
                memcpy(gn, c_->name, (size_t)c_->namelen); gn[c_->namelen] = '.'; \
                memcpy(gn + c_->namelen + 1, at->name, (size_t)at->namelen); gn[gl] = 0; \
                G_ADD(gn, gl, gt, at->init, at, at->init_rank, c_->parent_ns, at->type); G_PRESENCE(asem); \
            } } while (0)
        #define IS_PLAIN_CLASS(D) ((D)->kind == TC_D_TYPE && (D)->aliased && (D)->aliased->kind == TC_T_CLASS)
        const char *src0 = tc_scope_cur_src(); const tc_module *mod0 = tc_scope_cur_module();
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < m->ndecls; i++) {
                tc_decl *d = m->decls[i];
                if (d) tc_scope_prefer_src(d->src_path, m);
                if (d && IS_PLAIN_CLASS(d)) {
                    if (!d->parent_ns) G_STATICS(d);               /* a class hoisted out of a namespace is collected in the
                                                                    * namespace walk below, at its written position */
                    continue;
                }
                if (d && d->kind == TC_D_NAMESPACE) {              /* namespace consts → "ns.NAME" globals (nested: "a.b.NAME"),
                                                                    * in written order: a nested namespace is entered where it stands */
                    struct { tc_decl *ns; int k; } st[64]; int sp = 0;
                    st[sp].ns = d; st[sp].k = 0; sp++;
                    while (sp > 0) {
                        tc_decl *ns = st[sp - 1].ns; int k = st[sp - 1].k;
                        if (k >= ns->nsubdecls) { sp--; continue; }
                        st[sp - 1].k = k + 1;
                        tc_decl *sd = ns->subdecls[k];
                        if (!sd) continue;
                        if (sd->kind == TC_D_NAMESPACE) {
                            if (sp < 64) { st[sp].ns = sd; st[sp].k = 0; sp++; }
                            else tc_diag_print(TC_RULE_TCE900, "namespace nesting deeper than 64 levels in '%.*s'\n", sd->namelen, sd->name);
                            continue;
                        }
                        if (IS_PLAIN_CLASS(sd)) { G_STATICS(sd); continue; }
                        if (sd->kind != TC_D_LET) continue;
                        for (int j = 0; j < sd->nvars; j++) {
                            tc_vardecl *v = &sd->vars[j];
                            if (v->dkind || !v->name) continue;
                            tc_scope *home = tc_scope_decl_home(a, cc->scope, cc->scope, sd);
                            tc_sem *vsem = v->type ? tc_lower_type_scoped(cc->sem, home, v->type) : NULL;
                            tc_ir_type gt = vsem ? tc_codegen_irtype(vsem) : tc_ir_scalar_t(TC_IRS_I64);
                            int isptr = gt.tag == TC_IRT_PTR;
                            if ((pass == 0) != isptr) continue;
                            int gl; const char *gn = tc_decl_dotted_name(a, ns, v->name, v->namelen, &gl);
                            G_ADD(gn, gl, gt, v->init, v, v->init_rank, ns, v->type); G_PRESENCE(vsem);
                        }
                    }
                    continue;
                }
                if (!d || d->kind != TC_D_LET) continue;
                for (int j = 0; j < d->nvars; j++) {
                    tc_vardecl *v = &d->vars[j];
                    for (int e = 0; v->dkind && e < v->ndelems; e++) {
                        tc_vardecl *ev = &v->dvars[e];
                        if (!ev->name) continue;
                        tc_ir_type gt = ev->dsem ? tc_codegen_irtype((tc_sem *)ev->dsem) : tc_ir_scalar_t(TC_IRS_I64);
                        if ((pass == 0) != (gt.tag == TC_IRT_PTR)) continue;
                        G_ADD(ev->name, ev->namelen, gt, v->init, ev, v->init_rank, NULL, NULL);
                        tmp[ng - 1].dsource = v;
                        G_PRESENCE((tc_sem *)ev->dsem);
                    }
                    if (v->dkind || !v->name) continue;
                    tc_sym *y = NULL;                              /* ITS symbol (by variable, not by name: two files may share the name) */
                    for (int q = 0; cc->scope && q < cc->scope->nsyms && !y; q++)
                        if (cc->scope->syms[q].kind == TC_SYM_VAR && cc->scope->syms[q].var == v) y = &cc->scope->syms[q];
                    tc_ir_type gt = y && y->type ? tc_codegen_irtype((tc_sem *)y->type) : tc_ir_scalar_t(TC_IRS_I64);
                    int isptr = gt.tag == TC_IRT_PTR;
                    if ((pass == 0) != isptr) continue;
                    G_ADD(v->name, v->namelen, gt, v->init, v, v->init_rank, NULL, v->type); G_PRESENCE(y ? (tc_sem *)y->type : NULL);
                }
            }
        tc_scope_prefer_src(src0, mod0);
        #undef IS_PLAIN_CLASS
        #undef G_STATICS
        #undef G_PRESENCE
        #undef G_ADD
        if (ng > 65535) {              /* MOV_RG/MOV_GR D operand + loader count are u16 */
            tc_diag_print(TC_RULE_TCE900, "%d module-level globals exceed the bytecode limit of 65535\n", ng);
            nglobals_over = 1; ng = 0;
        }
        if (ng > 0) {
            p->globals = (tc_ir_global *)tc_arena_alloc(a, sizeof(tc_ir_global) * (size_t)ng);
            for (int i = 0; i < ng; i++) p->globals[i] = tmp[i];
            p->nglobals = ng;
        }
        free(tmp);
        #undef G_GROW
    return nglobals_over;
}

/* Phase 4 of tc_codegen_module: the non-generic top-level functions + class methods, lowered in parallel. */
/* non-generic top-level functions + class methods — lowered in PARALLEL. Each job runs in its own
 * arena + program fragment; the only shared state touched is the self-locked type intern table and
 * mono registry. Fragments are merged in job (= decl) order, so output is byte-identical to serial. */
static void cg_lower_toplevel(cg_ctx *root, int nthreads) {
    tc_ir_program *p = root->prog; tc_module *m = root->mod;
    cg_job *jobs = NULL; int njobs = 0, jcap = 0;
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d) continue;
        if (d->kind == TC_D_FN && d->name && d->ngenerics == 0) {
            if (njobs == jcap) { jcap = jcap ? jcap * 2 : 16; jobs = realloc(jobs, sizeof(cg_job) * (size_t)jcap); }
            jobs[njobs].decl = d; jobs[njobs].method = -1; jobs[njobs].impl = NULL; jobs[njobs].ns = NULL; njobs++;
        } else if (d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_CLASS) {
            add_class_jobs(&jobs, &njobs, &jcap, root, d, d->parent_ns);   /* a class hoisted out of a namespace keeps its namespace context */
        } else if (d->kind == TC_D_PROTOTYPE && d->ngenerics == 0) {   /* `prototype V { … }` — static-dispatch methods (hoisted ones keep their namespace) */
            tc_decl *target = proto_target(root, d);
            if (target && target->ngenerics > 0) continue;   /* a generic struct's: instantiated on demand, like a generic class's */
            for (int k = 0; k < d->nmethods; k++) {
                if (d->methods[k].ngenerics > 0) continue;   /* METHOD-level generic: instantiated on demand, like a class's */
                if (njobs == jcap) { jcap = jcap ? jcap * 2 : 16; jobs = realloc(jobs, sizeof(cg_job) * (size_t)jcap); }
                jobs[njobs].decl = d; jobs[njobs].method = k; jobs[njobs].impl = NULL; jobs[njobs].ns = d->parent_ns; njobs++;
            }
        } else if (d->kind == TC_D_NAMESPACE) {                        /* namespace fns → "ns.fn" functions (nested: "a.b.fn") */
            add_namespace_fn_jobs(&jobs, &njobs, &jcap, d);
        }
    }
    if (njobs > 0) {
        tc_opt_init();   /* single-threaded: workers only read the opt mask (race-free before fork) */
        tc_arena *jarenas = (tc_arena *)malloc(sizeof(tc_arena) * (size_t)njobs);
        tc_ir_program *frags = (tc_ir_program *)malloc(sizeof(tc_ir_program) * (size_t)njobs);
        for (int j = 0; j < njobs; j++) tc_arena_init(&jarenas[j], 1u << 16);   /* 64 KiB blocks per job */
        cg_par pc = { root, p, jobs, jarenas, frags };
        int eff = njobs < MT_MIN_PARALLEL_JOBS ? 1 : nthreads;   /* small modules: overhead > work → serial */
        tc_pool_parallel_for(eff, njobs, cg_lower_job, &pc);
        for (int j = 0; j < njobs; j++)                                         /* merge in job order → deterministic */
            for (int k = 0; k < frags[j].nfuncs; k++) tc_ir_program_add(p, frags[j].funcs[k]);
        free(frags);
        p->warenas = jarenas; p->nwarenas = njobs;                             /* program owns the job arenas until release */
    }
    free(jobs);
}

/* Phase 5 of tc_codegen_module: a deterministic instantiation order for the mono drain. */
/* deterministic instantiation order under parallel lowering: sort the discovered mono set by its
 * (content-mangled) name before the drain; round-2+ instantiations then append sequentially. */
static void mono_sort(mono_reg *mono) {
    for (int i = 0; i < mono->n; i++)
        for (int j = i + 1; j < mono->n; j++) {
            int li = mono->insts[i].namelen, lj = mono->insts[j].namelen;
            int c = memcmp(mono->insts[i].name, mono->insts[j].name, (size_t)(li < lj ? li : lj));
            if (c > 0 || (c == 0 && li > lj)) { mono_inst t = mono->insts[i]; mono->insts[i] = mono->insts[j]; mono->insts[j] = t; }
        }
}

/* Phase 6 of tc_codegen_module: drain the monomorphization worklist to a fixpoint. */
/* drain the monomorphization worklist (instantiations may register more — fixpoint).
 * Copy each instantiation's fields to stable locals first: lowering can realloc mono.insts. */
static void cg_drain_mono(cg_ctx *root, mono_reg *mono) {
    tc_ir_program *p = root->prog; tc_arena *a = root->arena; tc_check *cc = root->cc;
    for (int i = 0; i < mono->n; i++) {
        if (mono->insts[i].lowered) continue;
        mono->insts[i].lowered = 1;
        mono->lowering = i;
        tc_decl *decl = mono->insts[i].decl;
        const char *nm = mono->insts[i].name; int nl = mono->insts[i].namelen, nb = mono->insts[i].nbinds;
        tc_gbind *gb = (tc_gbind *)tc_arena_alloc(a, sizeof(tc_gbind) * (size_t)(nb > 0 ? nb : 1));
        for (int j = 0; j < nb; j++) gb[j] = mono->insts[i].binds[j];
        if (mono->insts[i].method) {
            /* METHOD-level generic instantiation (§6): one body per (class args, method args), named
             * "<class mono>.<method>$<margs>". `this` reads as the CLASS instantiation — the method's
             * own T never reaches the receiver type. Same self-call rationale as the class branch. */
            tc_method *me = mono->insts[i].method;
            int nmb = mono->insts[i].nmbinds;
            tc_gbind *mb = (tc_gbind *)tc_arena_alloc(a, sizeof(tc_gbind) * (size_t)(nmb > 0 ? nmb : 1));
            for (int j = 0; j < nmb; j++) mb[j] = mono->insts[i].mbinds[j];
            int clen = decl->namelen; const char *cname = decl->kind == TC_D_TYPE ? type_ir_name(decl, &clen) : decl->name;
            if (nb > 0) {                                     /* generic class: the receiver is its mono name */
                tc_sem *margs0[TC_MAX_GENERICS];
                for (int j = 0; j < nb && j < TC_MAX_GENERICS; j++) margs0[j] = gb[j].type;
                root->this_sem = tc_sem_nominal_g(cc->sem, decl, decl->name, decl->namelen, margs0, nb > TC_MAX_GENERICS ? TC_MAX_GENERICS : nb);
                cname = decl->aliased && decl->aliased->kind == TC_T_CLASS ? mono_get(root, decl, gb, nb, &clen)
                                                                           : struct_mono_name(root, decl, gb, nb, &clen);
            } else if (decl->aliased && decl->aliased->kind == TC_T_CLASS)
                root->this_sem = tc_sem_nominal(cc->sem, decl, decl->name, decl->namelen);
            tc_ir_program_add(p, lower_method_inst_g(root, decl, me, cname, clen, gb, nb, mb, nmb, nm, nl));   /* a struct prototype's: `this` from the checker, as in its job */
            root->this_sem = NULL;
        } else if (decl->kind == TC_D_TYPE && decl->aliased && decl->aliased->kind == TC_T_CLASS) {
            /* generic-class instantiation: lower EVERY method as "<mono>.<m>".
             * `this` must read as the INSTANTIATED type (Box<int>, not bare Box) — a
             * self-call `this.other()` resolves its callee through class_mono_name, which
             * needs the type ARGS to produce the mono name. Without this the call went out
             * as `Box.other` and failed to link (TCE900). */
            {
                tc_sem *margs0[TC_MAX_GENERICS];
                for (int j = 0; j < nb && j < TC_MAX_GENERICS; j++) margs0[j] = gb[j].type;
                root->this_sem = nb > 0 ? tc_sem_nominal_g(cc->sem, decl, decl->name, decl->namelen, margs0, nb > TC_MAX_GENERICS ? TC_MAX_GENERICS : nb)
                                       : tc_sem_nominal(cc->sem, decl, decl->name, decl->namelen);
            }
            for (int k = 0; k < decl->aliased->nmethods; k++) {
                if (decl->aliased->methods[k].ngenerics > 0) continue;   /* method-level generic: instantiated on demand (§6) */
                if (decl->ngenerics > 0 && decl->aliased->methods[k].is_static) continue;
                tc_ir_program_add(p, lower_method_inst(root, decl, &decl->aliased->methods[k], nm, nl, gb, nb));
            }
            root->this_sem = NULL;
            for (int s = 0; s < decl->aliased->nsupers; s++) {   /* + any reused impl-bundle methods (class overrides win) */
                tc_decl *idl = impl_decl_of(root, decl, decl->aliased->supers[s]);
                if (!idl) continue;
                tc_sem *margs[TC_MAX_GENERICS];
                for (int j = 0; j < nb && j < TC_MAX_GENERICS; j++) margs[j] = gb[j].type;
                root->this_sem = nb > 0 ? tc_sem_nominal_g(cc->sem, decl, decl->name, decl->namelen, margs, nb > TC_MAX_GENERICS ? TC_MAX_GENERICS : nb)
                                       : tc_sem_nominal(cc->sem, decl, decl->name, decl->namelen);
                set_impl_binding(root, decl, idl);        /* bundle attr names → host field names */
                tc_gbind *ib = (tc_gbind *)tc_arena_alloc(a, sizeof(tc_gbind) * TC_MAX_GENERICS);
                int nib = impl_adoption_binds(root, decl, idl, gb, nb, ib, TC_MAX_GENERICS);
                for (int k = 0; k < idl->aliased->nmethods; k++) {
                    tc_method *bm = &idl->aliased->methods[k];
                    if (bm->ngenerics > 0) continue;
                    if (decl->ngenerics > 0 && bm->is_static) continue;
                    if (!impl_method_shadowed(root, decl, gb, nb, ib, nib, bm))
                        tc_ir_program_add(p, lower_method_inst_g(root, decl, bm, nm, nl, gb, nb, ib, nib, NULL, 0));
                }
                set_impl_binding(root, NULL, NULL);
                root->this_sem = NULL;
            }
        } else {
            root->ns = mono->insts[i].ns;
            tc_ir_func *inst = lower_fn_inst(root, decl, nm, nl, gb, nb);
            root->ns = NULL;
            tc_ir_program_add(p, inst);
        }
    }
    mono->lowering = -1;
}

/* Phase 7 of tc_codegen_module: the dispatch keys of overloaded names, bound.
 * A call through an interface asks for `name@` + the parameter types with every type parameter
 * bound (dispatch_key); a class instance answers to each of its methods under the same spelling of
 * its own bound parameter types. Two keys whose parameter types are one type are one key. The
 * instances are known only now, so the entries, name ids and slots these keys need are added here. */
typedef struct { const char *cls; int clslen; const char *key; int keylen; const char *fkey; int fkeylen;
                 const char *name; int namelen; tc_sem **types; int ntypes; const tc_decl *decl; int canon; } disp_entry;
typedef struct { const char *key; int keylen; const char *name; int namelen; tc_sem **types; int ntypes; } disp_canon;

static int disp_same_types(tc_check *cc, tc_sem **a, tc_sem **b, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i] == b[i]) continue;
        if (!a[i] || !b[i] || tc_sem_contains_named(a[i]) || tc_sem_contains_named(b[i])) return 0;
        if (!prove_type_ctx(cc, a[i], b[i], TC_REL_IDENTITY) || !prove_type_ctx(cc, b[i], a[i], TC_REL_IDENTITY)) return 0;
    }
    return 1;
}

static int disp_canon_of(tc_check *cc, disp_canon **cs, int *n, int *cap, const char *key, int kl, const char *name, int nl, tc_sem **types, int nt) {
    for (int i = 0; i < *n; i++)
        if ((*cs)[i].keylen == kl && memcmp((*cs)[i].key, key, (size_t)kl) == 0) return i;
    for (int i = 0; types && i < *n; i++)
        if ((*cs)[i].types && (*cs)[i].ntypes == nt && (*cs)[i].namelen == nl && memcmp((*cs)[i].name, name, (size_t)nl) == 0 &&
            disp_same_types(cc, (*cs)[i].types, types, nt)) return i;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 32; *cs = realloc(*cs, sizeof(disp_canon) * (size_t)*cap); }
    (*cs)[*n] = (disp_canon){ key, kl, name, nl, types, nt };
    return (*n)++;
}

static void disp_class_entries(cg_ctx *root, tc_decl *d, const char *cn, int cnl, tc_gbind *gb, int nb, disp_entry **es, int *n, int *cap) {
    tc_ir_program *p = root->prog; tc_arena *a = root->arena; tc_check *cc = root->cc;
    for (int sp = -1; sp < d->aliased->nsupers; sp++) {
        tc_decl *idl = sp < 0 ? d : impl_decl_of(root, d, d->aliased->supers[sp]);
        if (!idl || !idl->aliased) continue;
        tc_gbind ib[TC_MAX_GENERICS]; tc_gbind *mb = gb; int nmb = nb;
        if (sp >= 0) { nmb = impl_adoption_binds(root, d, idl, gb, nb, ib, TC_MAX_GENERICS); mb = ib; }
        for (int k = 0; k < idl->aliased->nmethods; k++) {
            const tc_method *me = &idl->aliased->methods[k];
            if (me->is_static || me->is_local || me->ngenerics > 0 || (me->namelen == 4 && memcmp(me->name, "init", 4) == 0)) continue;
            if (sp >= 0 && impl_method_shadowed(root, d, gb, nb, ib, nmb, me)) continue;
            int fkl; const char *fkey = method_key(root, me, &fkl);
            for (int x = -1; x < me->nalts; x++) {
                tc_method as = *me;
                if (x >= 0) { as.name = me->alts[x].name; as.namelen = me->alts[x].namelen; }
                if (!tc_ir_method_overloaded(p, as.name, as.namelen)) continue;
                tc_sem **types = NULL; int kl;
                const char *key = method_key_types(p, a, cc, &as, mb, nmb, &types, &kl);
                if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *es = realloc(*es, sizeof(disp_entry) * (size_t)*cap); }
                (*es)[(*n)++] = (disp_entry){ cn, cnl, key, kl, fkey, fkl, as.name, as.namelen, types, as.nparams, d, -1 };
            }
        }
    }
}

static int cg_bind_dispatch(cg_ctx *root, mono_reg *mono, cg_shapes *kept) {
    tc_ir_program *p = root->prog; tc_module *m = root->mod; tc_arena *a = root->arena; tc_check *cc = root->cc;
    if (p->novl == 0) return 0;
    disp_entry *es = NULL; int ne = 0, ecap = 0;
    const char *src0 = tc_scope_cur_src(); const tc_module *mod0 = tc_scope_cur_module();
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_CLASS) continue;
        tc_scope_prefer_src(d->src_path, m);
        if (d->ngenerics == 0) {
            int cnl; const char *cn = type_ir_name(d, &cnl);
            disp_class_entries(root, d, cn, cnl, NULL, 0, &es, &ne, &ecap);
        } else for (int x = 0; x < mono->n; x++) {
            mono_inst *mi = &mono->insts[x];
            if (mi->decl != d || mi->method) continue;
            disp_class_entries(root, d, mi->name, mi->namelen, mi->binds, mi->nbinds, &es, &ne, &ecap);
        }
    }
    tc_scope_prefer_src(src0, mod0);
    disp_canon *cs = NULL; int ncs = 0, ccap = 0;
    for (int i = 0; i < ne; i++)
        es[i].canon = disp_canon_of(cc, &cs, &ncs, &ccap, es[i].key, es[i].keylen, es[i].name, es[i].namelen, es[i].types, es[i].ntypes);
    int nclasskeys = ncs, changed = 0, failed = 0;
    for (int fi = 0; fi < p->nfuncs; fi++) {                          /* the uses, in program order */
        tc_ir_func *f = p->funcs[fi];
        for (int k = 0; k < f->ncode; k++) {
            tc_ir_instr *in = &f->code[k];
            if ((in->op != TC_IROP_CALL_METHOD && in->op != TC_IROP_HAS_METHOD) || !in->name) continue;
            cg_dsig *sig = NULL;
            for (int z = 0; z < mono->ndsigs && !sig; z++)
                if (mono->dsigs[z].keylen == in->namelen && memcmp(mono->dsigs[z].key, in->name, (size_t)in->namelen) == 0) sig = &mono->dsigs[z];
            if (!sig) continue;
            int c = disp_canon_of(cc, &cs, &ncs, &ccap, sig->key, sig->keylen, sig->name, sig->namelen, sig->types, sig->ntypes);
            in->name = cs[c].key; in->namelen = cs[c].keylen;
            in->imm = -2 - c;                                         /* settled below */
        }
    }
    /* the entries a class instance needs beyond its functions' own names */
    int nold = p->nmaliases, nnew = 0;
    tc_ir_malias *add = NULL; const tc_decl **adecl = NULL;
    for (int i = 0; i < ne; i++) {
        disp_canon *c = &cs[es[i].canon];
        if (c->keylen == es[i].fkeylen && memcmp(c->key, es[i].fkey, (size_t)c->keylen) == 0) continue;
        int have = 0;
        for (int z = 0; z < nnew && !have; z++)
            have = add[z].clslen == es[i].clslen && memcmp(add[z].cls, es[i].cls, (size_t)es[i].clslen) == 0 &&
                   add[z].ikeylen == c->keylen && memcmp(add[z].ikey, c->key, (size_t)c->keylen) == 0;
        int dcl; const char *dc = type_ir_name(es[i].decl, &dcl);
        for (int z = 0; z < nold && !have; z++)
            have = p->maliases[z].clslen == dcl && memcmp(p->maliases[z].cls, dc, (size_t)dcl) == 0 &&
                   p->maliases[z].ikeylen == c->keylen && memcmp(p->maliases[z].ikey, c->key, (size_t)c->keylen) == 0 &&
                   p->maliases[z].ckeylen == es[i].fkeylen && memcmp(p->maliases[z].ckey, es[i].fkey, (size_t)es[i].fkeylen) == 0;
        if (have) continue;
        add = realloc(add, sizeof(*add) * (size_t)(nnew + 1));
        adecl = realloc(adecl, sizeof(*adecl) * (size_t)(nnew + 1));
        add[nnew] = (tc_ir_malias){ es[i].cls, es[i].clslen, c->key, c->keylen, es[i].fkey, es[i].fkeylen, 1 };
        adecl[nnew] = es[i].decl; nnew++;
    }
    int newnames = 0;
    for (int c = 0; c < ncs; c++) if (tc_ir_method_name_id(p, cs[c].key, cs[c].keylen) < 0) {
        int used = c >= nclasskeys;
        for (int z = 0; z < nnew && !used; z++) used = add[z].ikey == cs[c].key;
        if (used) newnames++;
    }
    if (nnew > 0 || newnames > 0) {
        changed = 1;
        int n = p->nmnames + newnames, k = p->nmnames;
        const char **names = (const char **)tc_arena_alloc(a, sizeof(char *) * (size_t)n);
        int *lens = (int *)tc_arena_alloc(a, sizeof(int) * (size_t)n);
        for (int i = 0; i < p->nmnames; i++) { names[i] = p->mnames[i]; lens[i] = p->mnamelens[i]; }
        int *solo = newnames > 0 ? (int *)malloc(sizeof(int) * (size_t)newnames) : NULL; int nsolo = 0;
        for (int c = 0; c < ncs; c++) if (tc_ir_method_name_id(p, cs[c].key, cs[c].keylen) < 0) {
            int used = c >= nclasskeys;
            for (int z = 0; z < nnew && !used; z++) used = add[z].ikey == cs[c].key;
            if (!used) continue;
            names[k] = cs[c].key; lens[k] = cs[c].keylen;
            if (c >= nclasskeys) solo[nsolo++] = k;
            k++;
        }
        p->mnames = names; p->mnamelens = lens; p->nmnames = n;
        tc_ir_malias *al = (tc_ir_malias *)tc_arena_alloc(a, sizeof(tc_ir_malias) * (size_t)(nold + nnew + 1));
        for (int z = 0; z < nnew; z++) al[z] = add[z];               /* an instance's own entry is found before its declaration's */
        for (int z = 0; z < nold; z++) al[nnew + z] = p->maliases[z];
        p->maliases = al; p->nmaliases = nold + nnew;
        /* shapes: the ones coloured before, one more per class instance with new entries, one per key only a use names */
        int nsh = kept->n, shcap = kept->n + nnew + nsolo + 1, nid = 0, idcap = 0; int *ids = NULL;
        tc_color_shape *csh = (tc_color_shape *)malloc(sizeof(tc_color_shape) * (size_t)shcap);
        int *xoff = (int *)malloc(sizeof(int) * (size_t)shcap), *xlen = (int *)malloc(sizeof(int) * (size_t)shcap);
        for (int i = 0; i < kept->n; i++) { csh[i].ids = kept->ids + kept->off[i]; csh[i].nids = kept->len[i]; }
        #define ID_PUSH(V) do { if (nid == idcap) { idcap = idcap ? idcap * 2 : 64; ids = realloc(ids, sizeof(int) * (size_t)idcap); } ids[nid++] = (V); } while (0)
        for (int z = 0; z < nnew; z++) {
            int first = 1;
            for (int y = 0; y < z && first; y++) first = !(add[y].clslen == add[z].clslen && memcmp(add[y].cls, add[z].cls, (size_t)add[z].clslen) == 0);
            if (!first) continue;
            int start = nid;
            for (int i = 0; i < kept->n; i++) if (kept->decl[i] == adecl[z])
                for (int q = 0; q < kept->len[i]; q++) ID_PUSH(kept->ids[kept->off[i] + q]);
            for (int y = z; y < nnew; y++)
                if (add[y].clslen == add[z].clslen && memcmp(add[y].cls, add[z].cls, (size_t)add[z].clslen) == 0)
                    ID_PUSH(tc_ir_method_name_id(p, add[y].ikey, add[y].ikeylen));
            xoff[nsh] = start; xlen[nsh] = nid - start; nsh++;
        }
        for (int z = 0; z < nsolo; z++) { int start = nid; ID_PUSH(solo[z]); xoff[nsh] = start; xlen[nsh] = 1; nsh++; }
        #undef ID_PUSH
        for (int i = kept->n; i < nsh; i++) { csh[i].ids = ids + xoff[i]; csh[i].nids = xlen[i]; }
        tc_coloring col;
        if (tc_color_assign(a, csh, nsh, n, TC_MAX_COLOR_SLOTS, &col) != 0) {
            if (col.nslots > TC_MAX_COLOR_SLOTS)
                tc_diag_print(TC_RULE_TCE900, "method coloring needs %d slots, over the %d the bytecode can encode\n", col.nslots, TC_MAX_COLOR_SLOTS);
            else
                tc_diag_print(TC_RULE_TCE900, "method coloring failed to allocate (%d name(s), %d shape(s))\n", n, nsh);
            failed = 1;
        }
        p->mslots = col.slot; p->num_method_slots = col.nslots;
        if (getenv("TYPEC_DEBUG_COLOR"))
            fprintf(stderr, "[color] bound keys: %d name(s), %d shape(s) -> %d slot(s), %d entr%s added\n", n, nsh, col.nslots, nnew, nnew == 1 ? "y" : "ies");
        free(csh); free(xoff); free(xlen); free(ids); free(solo);
    }
    for (int fi = 0; fi < p->nfuncs && !failed; fi++) {
        tc_ir_func *f = p->funcs[fi];
        for (int k = 0; k < f->ncode; k++) {
            tc_ir_instr *in = &f->code[k];
            if (in->op == TC_IROP_CALL_METHOD && in->name && (changed || in->imm < -1)) {
                in->imm = tc_ir_method_slot(p, in->name, in->namelen);
                if (in->imm < 0) {
                    tc_diag_print(TC_RULE_TCE900, "internal: method '%.*s' has no dispatch slot (in '%.*s')\n", in->namelen, in->name, f->namelen, f->name);
                    f->errors++;
                }
            } else if (in->op == TC_IROP_HAS_METHOD && in->name && in->imm < -1) {
                in->imm = tc_ir_method_name_id(p, in->name, in->namelen);
                if (in->imm < 0) {
                    tc_diag_print(TC_RULE_TCE900, "internal: method '%.*s' has no name id (in '%.*s')\n", in->namelen, in->name, f->namelen, f->name);
                    f->errors++;
                }
            }
        }
    }
    free(es); free(cs); free(add); free(adecl);
    return failed;
}

/* Conservative effect boundary for the spike, checked transitively before optimization.
 * Helpers may build and mutate local graphs, but cannot reach process/global storage,
 * call an unknown function value, or use language-level suspension operations.
 * Native FFI is a trusted boundary: GC-backed results must allocate through the
 * active core->gc and must not retain/return borrowed sender-heap pointers.
 * No VM allocation-path checks needed. */
static int arena_audit_func(tc_ir_program *p, int fi, unsigned char *seen) {
    if (seen[fi]) return 1;
    seen[fi] = 1;
    tc_ir_func *f = p->funcs[fi];
    for (int i = 0; i < f->ncode; i++) {
        tc_ir_instr *in = &f->code[i];
        int bad = 0;
        switch (in->op) {
        case TC_IROP_CALL: case TC_IROP_TAILREC: case TC_IROP_FUNC_REF: {
            int target = -1;
            for (int j = 0; j < p->nfuncs; j++)
                if (in->name && p->funcs[j]->namelen == in->namelen &&
                    !memcmp(p->funcs[j]->name, in->name, (size_t)in->namelen)) { target = j; break; }
            bad = target < 0 || !arena_audit_func(p, target, seen);
            break;
        }
        case TC_IROP_GLOBAL_GET: bad = in->type.tag != TC_IRT_SCALAR; break;
        case TC_IROP_GLOBAL_SET: case TC_IROP_CALL_METHOD:
        case TC_IROP_CORO_ALLOC: case TC_IROP_YIELD: case TC_IROP_CORO_RESUME:
        case TC_IROP_CORO_STATE:
        case TC_IROP_SPAWN: case TC_IROP_PROC_AWAIT: case TC_IROP_PROC_GET_ERR:
        case TC_IROP_PROC_KILL: case TC_IROP_PROC_PID: case TC_IROP_PROC_SELF: case TC_IROP_PROC_YIELD:
        case TC_IROP_PROC_NOTIFY: case TC_IROP_SHARED_SPAWN: case TC_IROP_CLOSE_ON_DROP:
        case TC_IROP_ASK_TOKEN: case TC_IROP_ASK_REPLY: case TC_IROP_ASK_WAIT:
        case TC_IROP_CHAN_NEW: case TC_IROP_CHAN_SEND: case TC_IROP_CHAN_RECV: case TC_IROP_CHAN_CLOSE:
        case TC_IROP_SELECT_BEGIN: case TC_IROP_SELECT_ADD_SEND: case TC_IROP_SELECT_ADD_RECV: case TC_IROP_SELECT_WAIT:
        case TC_IROP_ARENA_BEGIN: case TC_IROP_ARENA_END: case TC_IROP_EXIT:
            bad = 1; break;
        default: break;
        }
        if (bad) {
            const char *what = in->op == TC_IROP_CALL_METHOD ? "a method picked at run time"
                             : in->op == TC_IROP_GLOBAL_GET ? "a module-level value that is not a number, bool or enum"
                             : in->op == TC_IROP_GLOBAL_SET ? "a module-level assignment"
                             : in->op == TC_IROP_CALL || in->op == TC_IROP_TAILREC || in->op == TC_IROP_FUNC_REF ? "a call that reaches something outside its message"
                             : "a process, channel or coroutine operation";
            tc_diag_print(TC_RULE_BUILDER_UNPROVED_SAFETY, "message builder reaches %s in '%.*s'\n", what, f->namelen, f->name);
            return 0;
        }
    }
    return 1;
}

tc_ir_program *tc_codegen_module(tc_arena *a, tc_module *m, tc_check *cc, int nthreads) {
    tc_ir_program *p = (tc_ir_program *)tc_arena_alloc(a, sizeof(tc_ir_program));
    tc_ir_program_init(p, a);
    /* The mono registry allocates instantiation names from this arena under its OWN
     * lock, while the sem interner allocates from the same arena under a different
     * one. Neither excludes the other, so the arena itself has to. Declared here as
     * well as in tc_sem_ctx_init: each subsystem states its own requirement, and
     * neither depends on the other having been initialised first. */
    tc_arena_set_shared(a);
    mono_reg mono = { 0 }; mono.mod = m; mono.arena = a; mono.lowering = -1; tc_mutex_init(&mono.lock);
    cg_ctx root; memset(&root, 0, sizeof root); root.arena = a; root.cc = cc; root.mono = &mono; root.mod = m; root.prog = p;

    cg_name_types(a, m);
    cg_shapes shapes = { 0 };
    int nmethods_over = cg_color_methods(&root, &shapes);
    cg_number_ctors(&root);
    int nglobals_over = cg_lower_globals(&root);
    cg_lower_toplevel(&root, nthreads);
    mono_sort(&mono);
    cg_drain_mono(&root, &mono);
    nmethods_over |= cg_bind_dispatch(&root, &mono, &shapes);
    free(shapes.ids); free(shapes.off); free(shapes.len); free(shapes.decl);
    tc_mutex_destroy(&mono.lock);
    free(mono.insts); free(mono.dsigs);
    /* Every "exceeds what the bytecode can encode" condition blocks emission the
     * same way, and all of them must wait until funcs exist to have somewhere to
     * record the error. */
    if ((nglobals_over || nmethods_over) && p->nfuncs > 0) p->funcs[0]->errors++;
    for (int i = 0; i < p->nfuncs; i++) if (p->funcs[i]->is_arena_body) {
        unsigned char *seen = calloc((size_t)p->nfuncs, 1);
        if (!seen || !arena_audit_func(p, i, seen)) p->funcs[i]->errors++;
        free(seen);
    }
    tc_opt_run(p);   /* optimizer passes + IR validation (post-merge: serial and parallel
                      * compilation both reach here with the identical program) */
    return p;
}
