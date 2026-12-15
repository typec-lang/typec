/**
 * tc_rel.c - Type compatibility relations. See tc_rel.h.
 */

#include "tc_rel.h"
#include "tc_ast.h"
#include "tc_lower.h"
#include "tc_subtype.h"

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static int field_eq(const char *a, int al, const char *b, int bl) {
    return al == bl && memcmp(a, b, (size_t)al) == 0;
}

static int contains_named_guarded(tc_sem *t);

static int contains_named(tc_sem *t) {           /* a generic `T` anywhere inside (incl. `T[]`, `fn(T)`)? */
    if (!t) return 0;
    if (t->contains_contract) return contains_named_guarded(t);
    if (t->kind == TCS_NAMED) return 1;
    if ((t->kind == TCS_ARRAY || t->kind == TCS_NULLABLE) && contains_named(t->elem)) return 1;
    if (t->kind == TCS_FUNCTION && contains_named(t->elem)) return 1;
    for (int i = 0; i < t->nmembers; i++) if (contains_named(t->members[i])) return 1;
    return 0;
}
int tc_sem_contains_named(tc_sem *t) { return contains_named(t);
}

const char *tc_sem_channel_message_error(const tc_sem *type) {
    while (type && type->kind == TCS_NULLABLE) type = type->elem;
    if (!type) return NULL;
    if (type->kind == TCS_VOID) return "void";
    if (type->kind == TCS_NEVER) return "never";
    if (type->kind == TCS_TUPLE) return "a tuple";
    if (type->kind != TCS_NOMINAL) return NULL;
    if (type->decl == &tc_b_inbox) return "an inbox receive end";
    const tc_decl *decl = (const tc_decl *)type->decl;
    if (decl && decl->kind == TC_D_TYPE && decl->aliased && decl->aliased->kind == TC_T_IMPL)
        return "an impl";
    return NULL;
}

static int is_num(tc_sem_kind k) {
    return k == TCS_INT || k == TCS_UINT || k == TCS_BYTE || k == TCS_F32 || k == TCS_F64;
}

typedef struct { int fits, qualified; } contract_result;
typedef struct { tc_sem *a, *b; contract_result result; unsigned char state, mode; } relation_entry;
typedef struct { relation_entry local[16], *entries; size_t count, capacity; } relation_memo;
typedef struct { tc_sem *a, *b; } identity_state;
typedef struct {
    tc_sem_ctx *sem;
    relation_memo contracts, invariants, named;
    int contracts_ready, invariants_ready, named_ready;
    tc_nominal_fit_fn nominal_fit;
    tc_symbolic_fit_fn symbolic_fit;
    void *nominal_user;
    int strict_proof;
    tc_relation_proof_kind value_kind;
    identity_state *assumed;              /* the struct pairs of the running identity proof */
    int nassumed, assumed_cap;
    int ran_out;                          /* the proof reached its state budget: unfinished, not disproved */
    int abstract_args;                    /* the second attempt: shared arguments become symbols */
} relation_ctx;

static int assignable_impl(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx);
static void relation_ctx_init(relation_ctx *ctx, tc_sem_ctx *c);
static void relation_ctx_dispose(relation_ctx *ctx);
static int contract_storage_identity(tc_sem *a, tc_sem *b, relation_ctx *ctx);

static size_t relation_hash(tc_sem *a, tc_sem *b) {
    uint64_t h = ((uint64_t)(uintptr_t)a >> 3) ^ ((uint64_t)(uintptr_t)b * UINT64_C(0x9e3779b97f4a7c15));
    h ^= h >> 30; h *= UINT64_C(0xbf58476d1ce4e5b9); h ^= h >> 27;
    return (size_t)(h ^ (h >> 31));
}

static void relation_memo_init(relation_memo *memo) {
    memset(memo->local, 0, sizeof(memo->local));
    memo->entries = memo->local; memo->count = 0; memo->capacity = 16;
}

static relation_entry *relation_slot_mode(relation_memo *memo, tc_sem *a, tc_sem *b, unsigned char mode) {
    size_t index = (relation_hash(a, b) ^ mode) & (memo->capacity - 1);
    while (memo->entries[index].a || memo->entries[index].b) {
        if (memo->entries[index].a == a && memo->entries[index].b == b && memo->entries[index].mode == mode) return &memo->entries[index];
        index = (index + 1) & (memo->capacity - 1);
    }
    if ((memo->count + 1) * 10 >= memo->capacity * 7) {
        relation_entry *old = memo->entries;
        size_t old_capacity = memo->capacity;
        memo->capacity *= 2;
        memo->entries = calloc(memo->capacity, sizeof(*memo->entries));
        if (!memo->entries) abort();
        for (size_t i = 0; i < old_capacity; i++) {
            if (!old[i].a && !old[i].b) continue;
            size_t at = (relation_hash(old[i].a, old[i].b) ^ old[i].mode) & (memo->capacity - 1);
            while (memo->entries[at].a || memo->entries[at].b) at = (at + 1) & (memo->capacity - 1);
            memo->entries[at] = old[i];
        }
        if (old != memo->local) free(old);
        return relation_slot_mode(memo, a, b, mode);
    }
    memo->entries[index].a = a; memo->entries[index].b = b; memo->entries[index].mode = mode;
    memo->count++;
    return &memo->entries[index];
}

static relation_entry *relation_slot(relation_memo *memo, tc_sem *a, tc_sem *b) {
    return relation_slot_mode(memo, a, b, 0);
}

static void relation_memo_dispose(relation_memo *memo) {
    if (memo->entries != memo->local) free(memo->entries);
}

tc_sem *tc_sem_struct_common_prefix(tc_sem_ctx *c, tc_sem *a, tc_sem *b) {
    tc_sem *error = tc_sem_prim(c, TCS_ERROR);
    if (!a || !b || a->kind != TCS_STRUCT || b->kind != TCS_STRUCT) return error;
    if (tc_sem_equal(a, b)) return a;
    int readonly = tc_sem_is_const(a) || tc_sem_is_const(b);
    if (readonly) {
        a = tc_sem_unqual(c, tc_sem_const(c, a));
        b = tc_sem_unqual(c, tc_sem_const(c, b));
    }
    if (tc_sem_equal(a, b)) return readonly ? tc_sem_const(c, a) : a;
    relation_ctx ctx; relation_ctx_init(&ctx, c);
    ctx.strict_proof = 1;
    int count = 0;
    while (count < a->nmembers && count < b->nmembers &&
           field_eq(a->fnames[count], a->fnamelens[count], b->fnames[count], b->fnamelens[count]) &&
           contract_storage_identity(a->members[count], b->members[count], &ctx)) count++;
    relation_ctx_dispose(&ctx);
    if (!count) return error;
    tc_sem *result = count == a->nmembers ? a : count == b->nmembers ? b
                   : tc_sem_struct(c, a->fnames, a->fnamelens, a->members, count);
    return readonly ? tc_sem_const(c, result) : result;
}

static void relation_ctx_init(relation_ctx *ctx, tc_sem_ctx *c) {
    ctx->sem = c;
    ctx->assumed = NULL; ctx->nassumed = ctx->assumed_cap = 0;
    ctx->ran_out = ctx->abstract_args = 0;
    ctx->contracts_ready = ctx->invariants_ready = ctx->named_ready = 0;
    ctx->nominal_fit = NULL;
    ctx->symbolic_fit = NULL;
    ctx->nominal_user = NULL;
    ctx->strict_proof = 0;
    ctx->value_kind = TC_REL_CONVERSION_FREE;
}

static void relation_ctx_dispose(relation_ctx *ctx) {
    if (ctx->contracts_ready) relation_memo_dispose(&ctx->contracts);
    if (ctx->invariants_ready) relation_memo_dispose(&ctx->invariants);
    if (ctx->named_ready) relation_memo_dispose(&ctx->named);
    free(ctx->assumed);
}

static int contains_named_ctx(tc_sem *t, relation_ctx *ctx) {
    if (!ctx) return contains_named(t);
    if (!t) return 0;
    if (t->kind == TCS_NAMED) return 1;
    if (!ctx->named_ready) {
        relation_memo_init(&ctx->named); ctx->named_ready = 1;
    }
    relation_entry *entry = relation_slot(&ctx->named, t, NULL);
    if (entry->state == 2) return entry->result.fits;
    if (entry->state == 1) return 0;
    entry->state = 1;
    int found = 0;
    if (t->kind == TCS_ARRAY || t->kind == TCS_NULLABLE || t->kind == TCS_FUNCTION)
        found = contains_named_ctx(t->elem, ctx);
    for (int i = 0; i < t->nmembers && !found; i++)
        found = contains_named_ctx(t->members[i], ctx);
    if (!found && t->kind == TCS_FUNCTION)
        found = contains_named_ctx(tc_sem_guard_type(t), ctx);
    entry = relation_slot(&ctx->named, t, NULL);
    entry->result.fits = found; entry->state = 2;
    return found;
}

static int contains_named_guarded(tc_sem *t) {
    relation_ctx ctx; relation_ctx_init(&ctx, NULL);
    int result = contains_named_ctx(t, &ctx);
    relation_ctx_dispose(&ctx);
    return result;
}

static int symbolic_obligation(tc_sem *from, tc_sem *to, tc_relation_proof_kind kind, relation_ctx *ctx) {
    if (!ctx || !ctx->strict_proof) return 1;
    if (!ctx->symbolic_fit) return 0;
    if (!ctx->named_ready) {
        relation_memo_init(&ctx->named); ctx->named_ready = 1;
    }
    unsigned char mode = (unsigned char)(2 + kind);
    relation_entry *entry = relation_slot_mode(&ctx->named, from, to, mode);
    if (entry->state == 2) return entry->result.fits;
    if (entry->state == 1) return 0;
    entry->state = 1;
    int fits = ctx->symbolic_fit(ctx->nominal_user, from, to, kind);
    entry = relation_slot_mode(&ctx->named, from, to, mode);
    entry->result.fits = fits; entry->state = 2;
    return fits;
}

/* A struct, or a nominal naming one: a generic instance or a recursive back-edge. */
static int struct_like(const tc_sem *t) {
    if (t->kind == TCS_STRUCT) return 1;
    if (t->kind != TCS_NOMINAL || t->ctor || !t->decl) return 0;
    const tc_decl *d = t->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRUCT;
}

static tc_sem *struct_fields(tc_sem_ctx *c, tc_sem *t) {
    return t->kind == TCS_STRUCT ? t : tc_lower_struct_instance(c, t);
}

static int variant_like(const tc_sem *t) {
    if (t->kind != TCS_NOMINAL || !t->decl) return 0;
    const tc_decl *d = t->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_VARIANT;
}

static int iface_like(const tc_sem *t) {
    if (t->kind == TCS_JOIN) {
        for (int i = 0; i < t->nmembers; i++) if (!iface_like(t->members[i])) return 0;
        return t->nmembers > 0;
    }
    if (t->kind != TCS_NOMINAL || t->ctor || !t->decl) return 0;
    const tc_decl *d = t->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_INTERFACE;
}

static const tc_type *strenum_body(const tc_sem *t) {
    if (t->kind != TCS_NOMINAL || !t->decl) return NULL;
    const tc_decl *d = t->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRENUM ? d->aliased : NULL;
}

static int enum_like(const tc_sem *t) {
    if (t->kind != TCS_NOMINAL || !t->decl || t->decl == &tc_b_chanstatus || t->decl == &tc_b_procstatus) return 0;
    const tc_decl *d = t->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_ENUM;
}

int tc_enum_decls_identical(const tc_decl *a, const tc_decl *b) {
    if (a == b) return 1;
    const tc_type *x = a->aliased, *y = b->aliased;
    if (x->enc != y->enc || x->necases != y->necases || x->necases > 256) return 0;
    for (int i = 0; i < x->necases; i++)
        if (!field_eq(x->ecases[i].name, x->ecases[i].namelen, y->ecases[i].name, y->ecases[i].namelen)) return 0;
    tc_enum_value xv[256], yv[256];
    tc_enum_values(x, xv); tc_enum_values(y, yv);
    for (int i = 0; i < x->necases; i++)
        if (xv[i].overflow || yv[i].overflow || tc_enum_value_compare(xv[i], yv[i])) return 0;
    return 1;
}

/* A proof symbol stands for any type, so it equals only itself and no generic deferral applies. */
static int proof_symbol(const tc_sem *t) {
    return t->kind == TCS_NAMED && t->namelen > 10 && memcmp(t->name, "$identity$", 10) == 0;
}

static int mentions_symbol(const tc_sem *t, const char *name, int len) {
    if (!t) return 0;
    if (t->kind == TCS_NAMED) return t->namelen == len && !memcmp(t->name, name, (size_t)len);
    if (mentions_symbol(t->elem, name, len)) return 1;
    for (int i = 0; i < t->nmembers; i++) if (mentions_symbol(t->members[i], name, len)) return 1;
    return 0;
}

/* Arguments the two sides share become symbols, in order of first use. What holds for a symbol
 * holds for the argument it stands for, and `GrowingA<S[]>` against `GrowingB<S[]>` reduces to the
 * state `GrowingA<S>` against `GrowingB<S>` again, which is how an expanding type closes. Sharing
 * is itself an obligation of the proof, so it is judged under the proof's assumptions. A symbol
 * still used by an argument that stays is not reused: it means something else there. Returns 1
 * when no argument stays: the two sides' arguments are fully related. */
static int abstract_shared_args(tc_sem **a, tc_sem **b, relation_ctx *ctx) {
    static const char *const names[16] = {
        "$identity$0", "$identity$1", "$identity$2", "$identity$3", "$identity$4", "$identity$5",
        "$identity$6", "$identity$7", "$identity$8", "$identity$9", "$identity$10", "$identity$11",
        "$identity$12", "$identity$13", "$identity$14", "$identity$15" };
    tc_sem *x = *a, *y = *b;
    if (x->kind != TCS_NOMINAL || y->kind != TCS_NOMINAL) return 0;
    if (!x->nmembers && !y->nmembers) return 1;
    if (!x->nmembers || !y->nmembers || x->nmembers > 16 || y->nmembers > 16) return 0;
    int group_x[16], group_y[16], ngroups = 0;
    for (int i = 0; i < x->nmembers; i++) group_x[i] = -1;
    for (int j = 0; j < y->nmembers; j++) group_y[j] = -1;
    for (int i = 0; i < x->nmembers; i++) {
        if (group_x[i] >= 0) continue;
        for (int j = 0; j < y->nmembers; j++) {
            if (group_y[j] >= 0 || !contract_storage_identity(x->members[i], y->members[j], ctx)) continue;
            if (group_x[i] < 0) group_x[i] = ngroups++;
            group_y[j] = group_x[i];
        }
        if (group_x[i] < 0) continue;
        for (int k = i + 1; k < x->nmembers; k++) if (x->members[k] == x->members[i]) group_x[k] = group_x[i];
    }
    if (!ngroups) return 0;
    int related = 1;
    for (int i = 0; i < x->nmembers; i++) related &= group_x[i] >= 0;
    for (int j = 0; j < y->nmembers; j++) related &= group_y[j] >= 0;
    tc_sem *symbols[16]; int next = 0;
    for (int g = 0; g < ngroups; g++) {
        for (;; next++) {
            if (next == 16) return 0;
            int len = (int)strlen(names[next]), used = 0;
            for (int i = 0; i < x->nmembers; i++) used |= group_x[i] < 0 && mentions_symbol(x->members[i], names[next], len);
            for (int j = 0; j < y->nmembers; j++) used |= group_y[j] < 0 && mentions_symbol(y->members[j], names[next], len);
            if (!used) break;
        }
        symbols[g] = tc_sem_named(ctx->sem, names[next], (int)strlen(names[next]));
        next++;
    }
    tc_sem *na[16], *nb[16];
    for (int i = 0; i < x->nmembers; i++) na[i] = group_x[i] < 0 ? x->members[i] : symbols[group_x[i]];
    for (int j = 0; j < y->nmembers; j++) nb[j] = group_y[j] < 0 ? y->members[j] : symbols[group_y[j]];
    tc_sem *ra = tc_sem_nominal_g(ctx->sem, x->decl, x->name, x->namelen, na, x->nmembers);
    tc_sem *rb = tc_sem_nominal_g(ctx->sem, y->decl, y->name, y->namelen, nb, y->nmembers);
    *a = tc_sem_is_const(x) ? tc_sem_const(ctx->sem, ra) : ra;
    *b = tc_sem_is_const(y) ? tc_sem_const(ctx->sem, rb) : rb;
    return related;
}

enum { IDENTITY_STATE_LIMIT = 256 };

static int variant_rows_identical(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    const tc_type *x = ((const tc_decl *)a->decl)->aliased, *y = ((const tc_decl *)b->decl)->aliased;
    if (x->nctors != y->nctors) return 0;
    for (int i = 0; i < x->nctors; i++) {
        const tc_vctor *from = &x->ctors[i], *to = NULL;
        for (int j = 0; j < y->nctors && !to; j++)
            if (field_eq(from->name, from->namelen, y->ctors[j].name, y->ctors[j].namelen)) to = &y->ctors[j];
        if (!to || from->nparams != to->nparams) return 0;
        for (int p = 0; p < from->nparams; p++) {
            if (!field_eq(from->params[p].name, from->params[p].namelen, to->params[p].name, to->params[p].namelen)) return 0;
            tc_sem *left = tc_lower_variant_payload(ctx->sem, a, &from->params[p]);
            tc_sem *right = tc_lower_variant_payload(ctx->sem, b, &to->params[p]);
            if (!left || !right || !contract_storage_identity(left, right, ctx)) return 0;
        }
    }
    return 1;
}

/* One pair of struct states: already assumed, or its fields match with the pair assumed. A failed
 * pair takes back the assumptions made under it. Running out of states is reported, never taken
 * as a match. */
static int struct_state_identity(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (ctx->ran_out) return 0;
    int variants = variant_like(a);
    if (ctx->abstract_args) abstract_shared_args(&a, &b, ctx);
    if (a == b) return 1;
    for (int i = 0; i < ctx->nassumed; i++)
        if (ctx->assumed[i].a == a && ctx->assumed[i].b == b) return 1;
    if (ctx->nassumed == IDENTITY_STATE_LIMIT) { ctx->ran_out = 1; return 0; }
    if (a->kind == TCS_NOMINAL && b->kind == TCS_NOMINAL && a->decl == b->decl &&
        a->nmembers == b->nmembers && !ctx->sem->global_scope) {
        for (int i = 0; i < a->nmembers; i++)
            if (!contract_storage_identity(a->members[i], b->members[i], ctx)) return 0;
        return 1;
    }
    tc_sem *fa = variants ? NULL : struct_fields(ctx->sem, a), *fb = variants ? NULL : struct_fields(ctx->sem, b);
    if (!variants && (!fa || !fb || fa->nmembers != fb->nmembers)) return 0;
    int mark = ctx->nassumed;
    if (ctx->nassumed == ctx->assumed_cap) {
        ctx->assumed_cap = ctx->assumed_cap ? ctx->assumed_cap * 2 : 16;
        ctx->assumed = realloc(ctx->assumed, sizeof(identity_state) * (size_t)ctx->assumed_cap);
        if (!ctx->assumed) abort();
    }
    ctx->assumed[ctx->nassumed++] = (identity_state){ a, b };
    int same = variants ? variant_rows_identical(a, b, ctx) : 1;
    for (int i = 0; !variants && i < fa->nmembers && same; i++)
        same = field_eq(fa->fnames[i], fa->fnamelens[i], fb->fnames[i], fb->fnamelens[i]) &&
               contract_storage_identity(fa->members[i], fb->members[i], ctx);
    if (!same) ctx->nassumed = mark;
    return same;
}

/* Spec 3.2: interfaces match their normalized requirements. Every requirement an instance carries, its
 * own headers and its supers', as callables with the instance's arguments put in. An interface join
 * carries the requirements of its members (spec 3.1.26). `self` is what `Self` stands for in every
 * requirement: the whole interface or join being read, or NULL for the header that declares each one.
 * Returns the count, or -1 when a declaration cannot be read or the capacity is exceeded. */
typedef struct { const tc_method *me; tc_sem *sig; } iface_row;
enum { IFACE_ROW_CAP = 128 };

static int iface_rows(tc_sem_ctx *c, tc_sem *t, tc_sem *self, iface_row *out, int n, int depth) {
    if (n < 0 || depth > 8 || !iface_like(t)) return -1;
    if (t->kind == TCS_JOIN) {
        for (int i = 0; i < t->nmembers && n >= 0; i++) n = iface_rows(c, t->members[i], self, out, n, depth + 1);
        return n;
    }
    const tc_type *body = ((const tc_decl *)t->decl)->aliased;
    for (int i = 0; i < body->nmethods; i++) {
        if (n == IFACE_ROW_CAP) return -1;
        tc_sem *sig = tc_lower_method_signature_as(c, t, &body->methods[i], self ? self : t);
        if (!sig || sig->kind != TCS_FUNCTION) return -1;
        out[n].me = &body->methods[i]; out[n].sig = sig; n++;
    }
    for (int i = 0; i < body->nsupers && n >= 0; i++)
        n = iface_rows(c, tc_lower_super_instance(c, t, i), self, out, n, depth + 1);
    return n;
}

/* Does a written type name `Self`? */
static int type_names_self(const tc_type *t) {
    if (!t) return 0;
    if (t->kind == TC_T_NAME && t->namelen == 4 && memcmp(t->name, "Self", 4) == 0) return 1;
    if (type_names_self(t->of) || type_names_self(t->ret)) return 1;
    for (int i = 0; i < t->nlist; i++) if (type_names_self(t->list[i])) return 1;
    for (int i = 0; i < t->ngargs; i++) if (type_names_self(t->gargs[i])) return 1;
    return 0;
}

/* Where a requirement writes `Self`: bit 0 for its result, bit 1 + i for parameter i. `Self` asks for
 * the implementing type itself, which a requirement that names the interface does not (spec 3.1.19). */
static unsigned self_places(const tc_method *me) {
    unsigned at = type_names_self(me->ret) ? 1u : 0u;
    for (int i = 0; i < me->nparams && i < 30; i++) if (type_names_self(me->params[i].type)) at |= 2u << i;
    return at;
}

/* One requirement under two headers: the same names, parameter types and mutability, purity and result. */
static int iface_row_identical(const iface_row *a, const iface_row *b, relation_ctx *ctx) {
    if (!tc_method_names_cover(a->me, b->me) || !tc_method_names_cover(b->me, a->me)) return 0;
    if (a->me->flows_self != b->me->flows_self || tc_sem_returns_new(a->sig) != tc_sem_returns_new(b->sig) ||
        (a->me->is_pure != 0) != (b->me->is_pure != 0) || a->sig->nmembers != b->sig->nmembers) return 0;
    for (int i = 0; i < a->sig->nmembers; i++)
        if (tc_sem_permissions(a->sig, i) != tc_sem_permissions(b->sig, i) ||
            !contract_storage_identity(a->sig->members[i], b->sig->members[i], ctx)) return 0;
    return contract_storage_identity(a->sig->elem, b->sig->elem, ctx);
}

static void assume_identity(relation_ctx *ctx, tc_sem *a, tc_sem *b) {
    if (ctx->nassumed == ctx->assumed_cap) {
        ctx->assumed_cap = ctx->assumed_cap ? ctx->assumed_cap * 2 : 16;
        ctx->assumed = realloc(ctx->assumed, sizeof(identity_state) * (size_t)ctx->assumed_cap);
        if (!ctx->assumed) abort();
    }
    ctx->assumed[ctx->nassumed++] = (identity_state){ a, b };
}

/* Two interface declarations are one type when each requirement of either has an identical one in the
 * other. The pair is assumed while its requirements are compared, so `fn next() -> Self` closes.
 * Over symbols, a pair of declarations met again with arguments the two sides do not share does not
 * keep the relation being proved (spec 3.2): it fails, so the next overload is tried. */
static int iface_state_identity(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (ctx->ran_out) return 0;
    int related = ctx->abstract_args ? abstract_shared_args(&a, &b, ctx) : 1;
    for (int i = 0; i < ctx->nassumed; i++)
        if (ctx->assumed[i].a == a && ctx->assumed[i].b == b) return 1;
    for (int i = 0; i < ctx->nassumed && !related; i++)
        if (ctx->assumed[i].a->decl == a->decl && ctx->assumed[i].b->decl == b->decl) return 0;
    if (ctx->nassumed == IDENTITY_STATE_LIMIT) { ctx->ran_out = 1; return 0; }
    iface_row *ra = malloc(sizeof(*ra) * IFACE_ROW_CAP * 2);
    if (!ra) abort();
    iface_row *rb = ra + IFACE_ROW_CAP;
    int na = iface_rows(ctx->sem, a, a, ra, 0, 0), nb = iface_rows(ctx->sem, b, b, rb, 0, 0);
    int same = na >= 0 && nb >= 0;
    int mark = ctx->nassumed;
    if (same) assume_identity(ctx, a, b);
    for (int side = 0; side < 2 && same; side++) {
        iface_row *from = side ? rb : ra, *to = side ? ra : rb;
        int nfrom = side ? nb : na, nto = side ? na : nb;
        for (int i = 0; i < nfrom && same; i++) {
            int found = 0;
            for (int j = 0; j < nto && !found; j++)
                found = self_places(from[i].me) == self_places(to[j].me) && iface_row_identical(&from[i], &to[j], ctx);
            same = found;
        }
    }
    if (!same) ctx->nassumed = mark;
    free(ra);
    return same;
}

/* An interface join holds every requirement of `need`: it is one interface with the requirements of
 * all its members (spec 3.1.26), so it fits an interface that asks for some of them. `Self` is read
 * first as the member that declares each requirement, then as the whole join against the whole of
 * `need`, the pair assumed while its requirements are compared. */
static int iface_join_covers(tc_sem_ctx *c, tc_sem *join, tc_sem *need, relation_ctx *ctx) {
    if (!iface_like(join) || !iface_like(need)) return 0;
    if (!ctx) {
        relation_ctx local; relation_ctx_init(&local, c);
        int covers = iface_join_covers(c, join, need, &local);
        relation_ctx_dispose(&local);
        return covers;
    }
    iface_row *have = malloc(sizeof(*have) * IFACE_ROW_CAP * 2);
    if (!have) abort();
    iface_row *want = have + IFACE_ROW_CAP;
    int covers = 0;
    for (int whole = 0; whole < 2 && !covers; whole++) {
        if (whole && ctx->nassumed == IDENTITY_STATE_LIMIT) break;
        int nhave = iface_rows(c, join, whole ? join : NULL, have, 0, 0), nwant = iface_rows(c, need, whole ? need : NULL, want, 0, 0);
        int mark = ctx->nassumed;
        covers = nhave >= 0 && nwant >= 0;
        if (whole && covers) assume_identity(ctx, need, join);
        for (int i = 0; i < nwant && covers; i++) {
            int found = 0;
            for (int j = 0; j < nhave && !found; j++) found = iface_row_identical(&want[i], &have[j], ctx);
            covers = found;
        }
        ctx->nassumed = mark;
    }
    free(have);
    return covers;
}

/* Spec 3.2: a finite proof over substituted states. The ground attempt decides most pairs; only
 * when it runs out of states, as an expanding type does, the attempt over symbols runs. */
static int state_identity(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    return iface_like(a) ? iface_state_identity(a, b, ctx) : struct_state_identity(a, b, ctx);
}

static int proved_identity(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (ctx->nassumed || ctx->abstract_args) return state_identity(a, b, ctx);
    ctx->ran_out = 0;
    int same = state_identity(a, b, ctx);
    ctx->nassumed = 0;
    if (!same && ctx->ran_out) {
        ctx->abstract_args = 1; ctx->ran_out = 0;
        same = state_identity(a, b, ctx);
        ctx->abstract_args = 0; ctx->nassumed = 0;
    }
    return same;
}

static int struct_identity(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (a->decl && a->decl == b->decl && !((const tc_decl *)a->decl)->ngenerics) return 1;
    return proved_identity(a, b, ctx);
}

static int contract_storage_identity(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    if (a->kind == TCS_ANY || b->kind == TCS_ANY || a->kind == TCS_ERROR || b->kind == TCS_ERROR)
        return !ctx->strict_proof;
    if (a->qualifiers != b->qualifiers) return 0;
    if (proof_symbol(a) || proof_symbol(b)) return 0;
    if (a->kind == TCS_NAMED || b->kind == TCS_NAMED)
        return symbolic_obligation(a, b, TC_REL_IDENTITY, ctx);
    if (struct_like(a) && struct_like(b)) return struct_identity(a, b, ctx);
    if (iface_like(a) && iface_like(b) && (a->decl != b->decl || a->kind == TCS_JOIN || b->kind == TCS_JOIN))
        return proved_identity(a, b, ctx);
    if (variant_like(a) && variant_like(b) && a->decl != b->decl) {
        if (a->ctorlen != b->ctorlen || (a->ctorlen && memcmp(a->ctor, b->ctor, (size_t)a->ctorlen))) return 0;
        return struct_identity(a, b, ctx);
    }
    if (enum_like(a) && enum_like(b) && a->decl != b->decl) return tc_enum_decls_identical(a->decl, b->decl);
    if (a->decl != b->decl && strenum_body(a) && strenum_body(b)) return tc_same_strenum_set(strenum_body(a), strenum_body(b));
    int set = a->kind == TCS_UNION || a->kind == TCS_JOIN;
    if (a->kind != b->kind || a->flag != b->flag || (!set && a->nmembers != b->nmembers)) return 0;
    if (a->decl != b->decl) return 0;
    if (a->ctorlen != b->ctorlen || (a->ctorlen && memcmp(a->ctor, b->ctor, (size_t)a->ctorlen))) return 0;
    if (!ctx->named_ready) {
        relation_memo_init(&ctx->named); ctx->named_ready = 1;
    }
    /* Name discovery uses (type, NULL); storage identity uses two non-null types.
     * Inside a proof a result rests on assumptions that may fail, so nothing is remembered. */
    int remember = !ctx->nassumed;
    relation_entry *entry = NULL;
    if (remember) {
        entry = relation_slot(&ctx->named, a, b);
        if (entry->state == 2) return entry->result.fits;
        if (entry->state == 1) return 0;
        entry->state = 1;
    }
    int same = contract_storage_identity(a->elem, b->elem, ctx);
    if (a->kind == TCS_FUNCTION) {
        same = same && tc_sem_returns_new(a) == tc_sem_returns_new(b) && tc_sem_guard_param(a) == tc_sem_guard_param(b) &&
               contract_storage_identity(tc_sem_guard_type(a), tc_sem_guard_type(b), ctx);
        for (int i = 0; i < a->nmembers && same; i++)
            same = tc_sem_permissions(a, i) == tc_sem_permissions(b, i);
    }
    if (set) {
        for (int direction = 0; direction < 2 && same; direction++) {
            tc_sem *from = direction ? b : a, *to = direction ? a : b;
            for (int i = 0; i < from->nmembers && same; i++) {
                int found = 0;
                for (int j = 0; j < to->nmembers && !found; j++)
                    found = contract_storage_identity(from->members[i], to->members[j], ctx);
                same = found;
            }
        }
    } else for (int i = 0; i < a->nmembers && same; i++)
        same = contract_storage_identity(a->members[i], b->members[i], ctx);
    if (remember) {
        entry = relation_slot(&ctx->named, a, b);
        entry->result.fits = same; entry->state = 2;
    }
    return same;
}

/* One type under two descriptions: names are structure, not identity (spec 3.2). */
static int types_identical(tc_sem_ctx *c, tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (a == b) return 1;
    if (ctx) return contract_storage_identity(a, b, ctx);
    relation_ctx local; relation_ctx_init(&local, c);
    int same = contract_storage_identity(a, b, &local);
    relation_ctx_dispose(&local);
    return same;
}

/* Two structs whose fields differ in count, name or order are different types whatever their
 * generic fields become, so this answers before any symbolic deferral. */
static int struct_layout_conflict(tc_sem *a, tc_sem *b) {
    while (a && b && a->kind == b->kind && (a->kind == TCS_ARRAY || a->kind == TCS_NULLABLE)) {
        a = a->elem; b = b->elem;
    }
    if (!a || !b || a->kind != TCS_STRUCT || b->kind != TCS_STRUCT) return 0;
    if (a->nmembers != b->nmembers) return 1;
    for (int i = 0; i < a->nmembers; i++)
        if (!field_eq(a->fnames[i], a->fnamelens[i], b->fnames[i], b->fnamelens[i]) ||
            struct_layout_conflict(a->members[i], b->members[i])) return 1;
    return 0;
}

/* Unknown generic shapes may defer, but known positions cannot erase a qualifier.
 * Completed pair results are shared by nested contract and storage comparisons. */
static int invariant_compare(tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (ctx->strict_proof) return contract_storage_identity(a, b, ctx);
    relation_memo *memo = &ctx->invariants;
    if (a == b || (!a->contains_const && !b->contains_const &&
                   !a->contains_contract && !b->contains_contract)) return 1;
    if (a->kind == TCS_ANY || b->kind == TCS_ANY ||
        a->kind == TCS_ERROR || b->kind == TCS_ERROR) return 1;
    if (a->qualifiers != b->qualifiers) return 0;
    if (a->kind != b->kind) return 1;
    relation_entry *entry = relation_slot(memo, a, b);
    if (entry->state == 2) return entry->result.fits;
    if (entry->state == 1) return 0;
    entry->state = 1;
    int matches = 1;
    if (a->kind == TCS_FUNCTION) {
        matches = a->nmembers == b->nmembers && a->flag == b->flag &&
                  tc_sem_returns_new(a) == tc_sem_returns_new(b) && tc_sem_guard_param(a) == tc_sem_guard_param(b);
        for (int i = 0; i < a->nmembers && matches; i++)
            matches = tc_sem_permissions(a, i) == tc_sem_permissions(b, i);
        tc_sem *ac = tc_sem_guard_type(a), *bc = tc_sem_guard_type(b);
        if (matches && ac != bc) {
            if (!ac || !bc) matches = 0;
            else if (contains_named_ctx(ac, ctx) || contains_named_ctx(bc, ctx))
                matches = invariant_compare(ac, bc, ctx);
            else matches = contract_storage_identity(ac, bc, ctx);
        }
    }
    int element = a->kind == TCS_ARRAY || a->kind == TCS_NULLABLE || a->kind == TCS_FUNCTION;
    int members = a->nmembers == b->nmembers ? a->nmembers : 0;
    if (a->kind == TCS_NOMINAL && a->decl != b->decl) members = 0;
    for (int i = element ? -1 : 0; i < members && matches; i++) {
        tc_sem *left = i < 0 ? a->elem : a->members[i];
        tc_sem *right = i < 0 ? b->elem : b->members[i];
        if (left && right) matches = invariant_compare(left, right, ctx);
    }
    entry = relation_slot(memo, a, b);
    entry->result.fits = matches; entry->state = 2;
    return matches;
}

static int invariant_qualifications(tc_sem_ctx *c, tc_sem *a, tc_sem *b, relation_ctx *ctx) {
    if (ctx && ctx->strict_proof) return contract_storage_identity(a, b, ctx);
    if (struct_layout_conflict(a, b)) return 0;
    if (a == b || (!a->contains_const && !b->contains_const &&
                   !a->contains_contract && !b->contains_contract)) return 1;
    if (!ctx) {
        relation_ctx local; relation_ctx_init(&local, c);
        int result = invariant_qualifications(c, a, b, &local);
        relation_ctx_dispose(&local);
        return result;
    }
    if (!ctx->invariants_ready) {
        relation_memo_init(&ctx->invariants); ctx->invariants_ready = 1;
    }
    return invariant_compare(a, b, ctx);
}

/* A generic ARGUMENT position is INVARIANT, with one exception: `never` on the source side
 * matches anything.
 *
 * The exception is not a convenience — partial inference depends on it. `Result.Ok(1)` pins
 * `T = int` and says nothing whatsoever about `E`, so `E` is recorded as `never`: a type with
 * no values, not a hole. `Result.Ok<int, never> -> Result<int, string>` is then safe, because
 * no value can ever occupy the slot being widened.
 *
 * Everything else must match exactly. A real narrowing aliases writable storage:
 *   fn poison(mut r: R<Small>) { if r is R.Ok { r.v = { b: 99 } } }
 *   let mut rb: R<Big> = R.Ok(big);  poison(rb);  rb.v.a      // reads a field that is gone
 * That is Java's array-store hole, ruled out at depth 0 by the invariance rule and here for
 * generic arguments. The reference accepts the program above and it misbehaves at runtime. */
static int garg_compatible(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (ctx && ctx->strict_proof) return contract_storage_identity(from, to, ctx);
    if (from == to) return 1;
    if (from->kind == TCS_NEVER) return 1;                   /* uninferred: no value lives here */
    if (from->kind == TCS_ANY || to->kind == TCS_ANY) return 1;
    if (from->kind == TCS_ERROR || to->kind == TCS_ERROR) return 1;
    if (from->qualifiers != to->qualifiers) return 0;
    if (contains_named_ctx(from, ctx) || contains_named_ctx(to, ctx))
        return invariant_qualifications(c, from, to, ctx);
    if (types_identical(c, from, to, ctx)) return 1;
    /* A constructor widening to its own variant INSIDE an argument, as in
     *   let nested = Result.Ok(Option.Some(42))   // Result.Ok<Option.Some<int>, never>
     *   return nested                             // -> Result<Option<int>, string>
     * This is information-LOSING — the same asymmetry that keeps `Box<int> -> Box` legal
     * (066). The narrowing direction (`Option<int>` where `Option.Some<int>` is wanted)
     * falls through and is still rejected. */
    if (from->kind == TCS_NOMINAL && to->kind == TCS_NOMINAL && from->ctor && !to->ctor &&
        from->decl == to->decl && from->nmembers == to->nmembers) {
        for (int i = 0; i < from->nmembers; i++)
            if (!garg_compatible(c, from->members[i], to->members[i], ctx)) return 0;
        return 1;
    }
    return 0;
}

static const tc_vctor *find_vctor(const tc_decl *d, const char *name, int len) {
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_VARIANT) return NULL;
    for (int i = 0; i < d->aliased->nctors; i++)
        if (d->aliased->ctors[i].namelen == len && memcmp(d->aliased->ctors[i].name, name, (size_t)len) == 0)
            return &d->aliased->ctors[i];
    return NULL;
}

/* Do two same-named constructors from DIFFERENT variants carry the same payload (spec 3.3.3)?
 * The payload names must match, since a payload is read by name, and the payload types must be
 * one type: a constructor payload is writable storage. Each side's payload is lowered in its own
 * declaration's home with its own type arguments put in. */
static int vctor_shapes_match(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    const tc_decl *fd = (const tc_decl *)from->decl, *td = (const tc_decl *)to->decl;
    const tc_vctor *fc = find_vctor(fd, from->ctor, from->ctorlen);
    const tc_vctor *tc = find_vctor(td, to->ctor, to->ctorlen);
    if (!fc || !tc || fc->nparams != tc->nparams) return 0;
    for (int i = 0; i < fc->nparams; i++) {
        if (!field_eq(fc->params[i].name, fc->params[i].namelen, tc->params[i].name, tc->params[i].namelen)) return 0;
        tc_sem *a = tc_lower_variant_payload(c, from, &fc->params[i]);
        tc_sem *b = tc_lower_variant_payload(c, to, &tc->params[i]);
        if (!a || !b || !types_identical(c, a, b, ctx)) return 0;
    }
    return 1;
}

/* Nested positions. Two different rules, because two different questions.
 *
 * MUTABLE positions — an array element or a struct field — are INVARIANT. Narrowing one creates
 * an ALIAS to writable storage, and a write through the narrow view is then misread by
 * every wide reader:
 *
 *     let bigs: Big[] = [{a: 1, b: "hello"}]
 *     let smalls: Small[] = bigs      // was allowed
 *     smalls[0] = {a: 2}              // stores a Small into an array of Big
 *     bigs[0].b                       // reads a field that is not there  -> crash
 *
 * Both typec and the Langium reference used to accept that program and both crashed on it —
 * Java's array-covariance hole, which Java and C# plug with a runtime store check and TypeScript
 * survives only by erasing. We compile to a real slot layout, so the TypeScript trade does not
 * carry over.
 *
 * IMMUTABLE positions — a nullable payload, a function return — stay covariant. They are
 * sound: `let s: Small? = big` binds a new slot, so `s = …` rebinds rather than writing
 * through, and a return is an output position. */

/* Channel payloads are invariant: identical interned types (including the same symbolic parameter),
 * or two structs of one structure. Preserve ordinary error recovery (spec 3.1.25). */
static int same_message_type(tc_sem_ctx *c, tc_sem *from, tc_sem *to) {
    if (from == to) return 1;
    if (from->kind == TCS_ANY || to->kind == TCS_ANY || from->kind == TCS_ERROR || to->kind == TCS_ERROR) return 1;
    return ((struct_like(from) && struct_like(to)) || (variant_like(from) && variant_like(to))) &&
           types_identical(c, from, to, NULL);
}

/* Two interfaces inferred from different pairs of classes, with one set of requirements (the order
 * of the joined branches must not change the type, spec 3.4.4). */
static int common_interfaces_same(const tc_sem *a, const tc_sem *b) {
    if (a->kind != TCS_NOMINAL || b->kind != TCS_NOMINAL || a->qualifiers != b->qualifiers || !a->decl || !b->decl) return 0;
    const tc_sem_iface *x = ((const tc_decl *)a->decl)->common_origin, *y = ((const tc_decl *)b->decl)->common_origin;
    return x && y && x->contract && y->contract && strcmp(x->contract, y->contract) == 0;
}

static int field_covariant(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (ctx && ctx->strict_proof) return contract_storage_identity(from, to, ctx);
    if (from == to || common_interfaces_same(from, to)) return 1;
    /* An UNKNOWN on either side is not a narrowing, so there is nothing to violate:
     * a generic parameter still to be substituted, gradual `any`, the error sentinel, and
     * the empty array literal's `never` element all land here. Rejecting these was an
     * over-reach — it broke generic code that never narrows anything. */
    if (contains_named_ctx(from, ctx) || contains_named_ctx(to, ctx))
        return invariant_qualifications(c, from, to, ctx);
    if (from->kind == TCS_ANY   || to->kind == TCS_ANY)   return 1;
    if (from->kind == TCS_ERROR || to->kind == TCS_ERROR) return 1;
    /* What is left is one type under two names, or a narrowing of a mutable position. A `never`
     * element (an empty literal typed with no target) is a narrowing too: `never[]` fits nothing,
     * so one such value cannot reach both an `int[]` and a `string[]`. */
    return types_identical(c, from, to, ctx);
}

static int contract_reference(tc_sem *t) {
    if (t->kind == TCS_STRUCT || t->kind == TCS_ARRAY || t->kind == TCS_JOIN ||
        t->kind == TCS_STRING || t->kind == TCS_FUNCTION) return 1;
    if (t->kind != TCS_NOMINAL || !t->decl) return 0;
    const tc_decl *d = t->decl;
    if (d == &tc_b_process || d == &tc_b_channel || d == &tc_b_sender ||
        d == &tc_b_receiver || d == &tc_b_inbox || d == &tc_b_coroutine) return 1;
    if (d->kind != TC_D_TYPE || !d->aliased) return 0;
    tc_type_kind_ast k = d->aliased->kind;
    return k == TC_T_STRUCT || k == TC_T_CLASS || k == TC_T_INTERFACE ||
           k == TC_T_VARIANT || k == TC_T_JOIN || k == TC_T_STRENUM ||
           (k == TC_T_OPAQUE && d->aliased->is_ptr);
}

static int nominal_contract_proof_allowed(tc_sem *from, tc_sem *to) {
    if (from->kind != TCS_NOMINAL || to->kind != TCS_NOMINAL ||
        (tc_sem_is_const(from) && !tc_sem_is_const(to))) return 0;
    const tc_decl *source = from->decl, *target = to->decl;
    if (!source || !target || source->kind != TC_D_TYPE || target->kind != TC_D_TYPE ||
        !source->aliased || !target->aliased) return 0;
    if (source->aliased->kind == TC_T_VARIANT && target->aliased->kind == TC_T_VARIANT) return 1;
    return target->aliased->kind == TC_T_INTERFACE &&
           (source->aliased->kind == TC_T_CLASS || source->aliased->kind == TC_T_INTERFACE);
}

static int contract_struct_prefix(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (tc_sem_is_const(from) && !tc_sem_is_const(to)) return 0;
    if (tc_sem_is_const(to)) {
        from = tc_sem_unqual(c, tc_sem_const(c, from));
        to = tc_sem_unqual(c, to);
    }
    if (from->nmembers < to->nmembers) return 0;
    for (int i = 0; i < to->nmembers; i++)
        if (!field_eq(from->fnames[i], from->fnamelens[i], to->fnames[i], to->fnamelens[i]) ||
            !contract_storage_identity(from->members[i], to->members[i], ctx)) return 0;
    return 1;
}

/* Guard claims describe values; nullable-basic widening changes no bool result representation. */
static int guard_implication(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (from == to) return 1;
    if (!from || !to) return 0;
    if (!ctx) {
        relation_ctx local; relation_ctx_init(&local, c);
        int fits = guard_implication(c, from, to, &local);
        relation_ctx_dispose(&local);
        return fits;
    }
    if (!ctx->contracts_ready) {
        relation_memo_init(&ctx->contracts); ctx->contracts_ready = 1;
    }
    relation_entry *entry = relation_slot_mode(&ctx->contracts, from, to, 1);
    if (entry->state == 2) return entry->result.fits;
    if (entry->state == 1) return 0;
    entry->state = 1;
    int fits;
    if (from->kind == TCS_ERROR || to->kind == TCS_ERROR ||
        from->kind == TCS_ANY || to->kind == TCS_ANY) fits = !ctx->strict_proof;
    else if (from->kind == TCS_NEVER) fits = 1;
    else if (to->kind == TCS_NULLABLE)
        fits = from->kind == TCS_NULL || guard_implication(c,
            from->kind == TCS_NULLABLE ? from->elem : from, to->elem, ctx);
    else if (from->kind == TCS_NULLABLE) fits = 0;
    else if (from->kind == TCS_STRUCT && to->kind == TCS_STRUCT)
        fits = contract_struct_prefix(c, from, to, ctx);
    else {
        tc_relation_proof_kind saved = ctx->value_kind;
        ctx->value_kind = TC_REL_GUARD_CLAIM;
        fits = assignable_impl(c, from, to, ctx);
        ctx->value_kind = saved;
        if (!fits && ctx->nominal_fit && nominal_contract_proof_allowed(from, to))
            fits = ctx->nominal_fit(ctx->nominal_user, from, to);
    }
    entry = relation_slot_mode(&ctx->contracts, from, to, 1);
    entry->result.fits = fits; entry->state = 2;
    return fits;
}

/* Return -1 when a recursive or contextual proof is required. */
static int contract_terminal(tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (from == to) return 1;
    if (!from || !to) return 0;
    if (from->kind == TCS_ERROR || to->kind == TCS_ERROR ||
        from->kind == TCS_ANY || to->kind == TCS_ANY) return !ctx->strict_proof;
    if (from->kind == TCS_NEVER) return 1;
    if (from->qualifiers || to->qualifiers) return -1;
    if (from->kind < TCS_PRIM_COUNT && to->kind < TCS_PRIM_COUNT) return 0;
    /* an unresolved type parameter accepts anything here, as in assignable_impl, `int?` included;
     * the call is judged again once it is bound */
    if (!ctx->strict_proof && (from->kind == TCS_NAMED || to->kind == TCS_NAMED)) return 1;
    return -1;
}

/* Only flat, terminal signatures bypass the shared recursive pair memo. */
static int contract_flat_callable(tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (from->kind != TCS_FUNCTION || to->kind != TCS_FUNCTION ||
        from->qualifiers || to->qualifiers) return -1;
    if (from->nmembers != to->nmembers || from->flag != to->flag) return 0;
    if (tc_sem_returns_new(to) && !tc_sem_returns_new(from)) return 0;
    for (int i = 0; i < from->nmembers; i++) {
        if (tc_sem_permissions(from, i) & ~tc_sem_permissions(to, i)) return 0;
        int fits = contract_terminal(to->members[i], from->members[i], ctx);
        if (fits != 1) return fits;
    }
    int fits = contract_terminal(from->elem, to->elem, ctx);
    if (fits != 1) return fits;
    tc_sem *claim = tc_sem_guard_type(to);
    if (!claim) return 1;
    if (tc_sem_guard_param(from) != tc_sem_guard_param(to) || !tc_sem_guard_type(from)) return 0;
    return tc_sem_guard_type(from) == claim ? 1 : -1;
}

/* A callable can reuse representations, never insert an argument/result adapter.
 * Nested calls and storage comparisons share this pair memo. */
static contract_result contract_compare(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    int terminal = contract_terminal(from, to, ctx);
    if (terminal >= 0) return (contract_result){ terminal, 0 };
    if (!ctx->contracts_ready) {
        int flat = contract_flat_callable(from, to, ctx);
        if (flat >= 0) return (contract_result){ flat, 0 };
    }
    if (!ctx->contracts_ready) {
        relation_memo_init(&ctx->contracts); ctx->contracts_ready = 1;
    }
    relation_memo *memo = &ctx->contracts;
    relation_entry *entry = relation_slot(memo, from, to);
    if (entry->state == 2) return entry->result;
    if (entry->state == 1) return (contract_result){ 0, 0 };
    entry->state = 1;
    int fits = 0;
    if (from->kind == TCS_FUNCTION && to->kind == TCS_FUNCTION) {
        fits = from->nmembers == to->nmembers && from->flag == to->flag &&
               (!tc_sem_returns_new(to) || tc_sem_returns_new(from));
        for (int i = 0; i < from->nmembers && fits; i++) {
            if (tc_sem_permissions(from, i) & ~tc_sem_permissions(to, i)) fits = 0;
            else fits = contract_compare(c, to->members[i], from->members[i], ctx).fits;
        }
        if (fits) fits = contract_compare(c, from->elem, to->elem, ctx).fits;
        tc_sem *claim = tc_sem_guard_type(to);
        if (fits && claim) {
            fits = tc_sem_guard_type(from) && tc_sem_guard_param(from) == tc_sem_guard_param(to);
            if (fits) fits = guard_implication(c, tc_sem_guard_type(from), claim, ctx);
        }
    } else if (from->kind == TCS_STRUCT && to->kind == TCS_STRUCT) {
        fits = contract_struct_prefix(c, from, to, ctx);
    } else if (from->kind == TCS_NULLABLE || to->kind == TCS_NULLABLE) {
        if (to->kind == TCS_NULLABLE) {
            if (from->kind == TCS_NULL) fits = contract_reference(to->elem);
            else if (from->kind == TCS_NULLABLE || contract_reference(from))
                fits = contract_compare(c, from->kind == TCS_NULLABLE ? from->elem : from, to->elem, ctx).fits;
        }
    } else if (from->kind == TCS_UNION) {
        fits = 1;
        for (int i = 0; i < from->nmembers && fits; i++)
            fits = contract_compare(c, from->members[i], to, ctx).fits;
    } else if (to->kind == TCS_UNION) {
        for (int i = 0; i < to->nmembers && !fits; i++)
            fits = contract_compare(c, from, to->members[i], ctx).fits;
    } else if (from->kind == TCS_TUPLE && to->kind == TCS_TUPLE) {
        fits = from->nmembers == to->nmembers;
        for (int i = 0; i < from->nmembers && fits; i++)
            fits = contract_compare(c, from->members[i], to->members[i], ctx).fits;
    } else {
        tc_relation_proof_kind saved = ctx->value_kind;
        ctx->value_kind = TC_REL_CONVERSION_FREE;
        fits = assignable_impl(c, from, to, ctx);
        ctx->value_kind = saved;
        if (!fits && ctx->nominal_fit && nominal_contract_proof_allowed(from, to))
            fits = ctx->nominal_fit(ctx->nominal_user, from, to);
    }
    entry = relation_slot(memo, from, to);
    entry->result = (contract_result){ fits, 0 }; entry->state = 2;
    return entry->result;
}

static int conversion_free(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (from == to) return 1;
    if (!ctx) {
        relation_ctx local; relation_ctx_init(&local, c);
        int result = conversion_free(c, from, to, &local);
        relation_ctx_dispose(&local);
        return result;
    }
    return contract_compare(c, from, to, ctx).fits;
}

int tc_sem_conversion_free(tc_sem_ctx *c, tc_sem *from, tc_sem *to,
                           tc_nominal_fit_fn nominal_fit, void *user) {
    if (!from || !to) return 0;
    relation_ctx ctx; relation_ctx_init(&ctx, c);
    ctx.nominal_fit = nominal_fit;
    ctx.nominal_user = user;
    int fits = conversion_free(c, from, to, &ctx);
    relation_ctx_dispose(&ctx);
    return fits;
}

int tc_sem_prove(tc_sem_ctx *c, tc_sem *from, tc_sem *to,
                 tc_relation_proof_kind kind, const tc_relation_proof *proof) {
    if (!from || !to) return 0;
    relation_ctx ctx; relation_ctx_init(&ctx, c);
    ctx.strict_proof = 1;
    if (proof) {
        ctx.nominal_fit = proof->nominal;
        ctx.symbolic_fit = proof->symbolic;
        ctx.nominal_user = proof->user;
    }
    int fits = 0;
    switch (kind) {
        case TC_REL_IDENTITY: fits = contract_storage_identity(from, to, &ctx); break;
        case TC_REL_CONVERSION_FREE: fits = conversion_free(c, from, to, &ctx); break;
        case TC_REL_GUARD_CLAIM: fits = guard_implication(c, from, to, &ctx); break;
    }
    relation_ctx_dispose(&ctx);
    return fits;
}

static int assignable_impl(tc_sem_ctx *c, tc_sem *from, tc_sem *to, relation_ctx *ctx) {
    if (from == to) return 1;                                   /* identity (interned) */
    if (from->kind == TCS_NEVER) return 1;                      /* bottom */
    if (to->kind == TCS_ANY || from->kind == TCS_ANY ||
        from->kind == TCS_ERROR || to->kind == TCS_ERROR) return !ctx || !ctx->strict_proof;
    if (tc_sem_is_const(from) || tc_sem_is_const(to)) {
        /* Nullable and union shells carry their restriction on the payload. */
        if (to->kind == TCS_NULLABLE) {
            if (from->kind == TCS_NULL) return 1;
            return assignable_impl(c, from->kind == TCS_NULLABLE ? from->elem : from, to->elem, ctx);
        }
        if (from->kind == TCS_NULLABLE) return 0;
        if (from->kind == TCS_UNION) {
            for (int i = 0; i < from->nmembers; i++)
                if (!assignable_impl(c, from->members[i], to, ctx)) return 0;
            return 1;
        }
        if (to->kind == TCS_UNION) {
            for (int i = 0; i < to->nmembers; i++)
                if (assignable_impl(c, from, to->members[i], ctx)) return 1;
            return 0;
        }
        if (!tc_sem_is_const(to)) return 0;
        /* Strip only after imposing the destination's readonly view on both sides. */
        from = tc_sem_unqual(c, tc_sem_const(c, from));
        to = tc_sem_unqual(c, to);
        if (from == to) return 1;
    }
    /* an unresolved/generic-parameter placeholder accepts (and flows) anywhere
     * until monomorphization + constraint checking handle it precisely */
    if (from->kind == TCS_NAMED || to->kind == TCS_NAMED)
        return symbolic_obligation(from, to, ctx ? ctx->value_kind : TC_REL_CONVERSION_FREE, ctx);

    /* a channel<T> provides both ends: assignable to sender<T> / receiver<T> */
    if (from->kind == TCS_NOMINAL && to->kind == TCS_NOMINAL && from->decl == &tc_b_channel &&
        (to->decl == &tc_b_sender || to->decl == &tc_b_receiver)) {
        if (ctx && ctx->strict_proof)
            return from->nmembers == 1 && to->nmembers == 1 &&
                   contract_storage_identity(from->members[0], to->members[0], ctx);
        if (to->nmembers == 0) return 1;                         /* same asymmetry as below */
        if (from->nmembers == 0) return 0;
        return same_message_type(c, from->members[0], to->members[0]);
    }

    if (enum_like(from) && enum_like(to) && from->decl != to->decl) return tc_enum_decls_identical(from->decl, to->decl);

    if (from->decl && from->decl == to->decl &&
        ((from->kind == TCS_NOMINAL && to->kind == TCS_STRUCT) || (from->kind == TCS_STRUCT && to->kind == TCS_NOMINAL)))
        return !ctx || !ctx->strict_proof || struct_identity(from, to, ctx);

    /* a string-enum value IS a string, and fits any string-enum that has all of its cases
     * (`"a"` -> `"a" | "b"`, a named enum <-> the same inline set); the reverse needs a check */
    if (from->kind == TCS_NOMINAL && from->decl && !from->ctor) {
        const tc_decl *fd = (const tc_decl *)from->decl;
        if (fd->kind == TC_D_TYPE && fd->aliased && fd->aliased->kind == TC_T_STRENUM) {
            if (to->kind == TCS_STRING) return 1;
            const tc_decl *td = to->kind == TCS_NOMINAL ? (const tc_decl *)to->decl : NULL;
            if (td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_STRENUM) {
                const tc_type *fs = fd->aliased, *ts = td->aliased;
                for (int i = 0; i < fs->nsenum; i++) {
                    int hit = 0;
                    for (int j = 0; j < ts->nsenum && !hit; j++)
                        hit = fs->senumlens[i] == ts->senumlens[j] &&
                              memcmp(fs->senum[i], ts->senum[j], (size_t)fs->senumlens[i]) == 0;
                    if (!hit) return 0;
                }
                return 1;
            }
        }
    }

    /* ---- variant constructor types -------------------------------------------------
     * `Result.Ok<int, never>` is the same decl and the same argument vector as
     * `Result<int, never>`, tagged with a constructor name; these four rules are the only
     * place the tag is consulted.
     *
     *   Result.Ok<…> -> Result<…>      OK      a constructor value IS a variant value
     *   Result<…>    -> Result.Ok<…>   NO      needs narrowing (`is` / `as!` / `as?`)
     *   Result.Ok<…> -> Result.Ok<…>   OK      same constructor
     *   Result.Ok<…> -> Result.Err<…>  NO      different constructor
     *
     * Constructor identity is the NAME plus the payload shape, NOT the owning variant, so
     * `Other.Ok -> Result.Ok` is legal when the payloads line up. That is deliberate — it is
     * what the reference's variants/correct/variant-cross-assignability.tc relies on, and
     * it is consistent with variants being structural in Type-C. */
    if (from->kind == TCS_NOMINAL && to->kind == TCS_NOMINAL && (from->ctor || to->ctor)) {
        if (!from->ctor) return 0;                          /* variant -> constructor: narrow first */
        if (to->ctor) {
            if (from->ctorlen != to->ctorlen ||             /* Ok -> Err */
                memcmp(from->ctor, to->ctor, (size_t)from->ctorlen) != 0) return 0;
            if (from->decl != to->decl) return vctor_shapes_match(c, from, to, ctx);
        } else if (from->decl != to->decl) {
            return 0;                                       /* Other.Ok -> Result: unrelated variants */
        }
        if (to->nmembers == 0) return !ctx || !ctx->strict_proof || from->nmembers == 0;
        if (from->nmembers == 0) return 0;
        if (from->nmembers != to->nmembers) return 0;
        for (int i = 0; i < from->nmembers; i++)
            if (!garg_compatible(c, from->members[i], to->members[i], ctx)) return 0;
        return 1;
    }

    /* Same nominal decl: assignable when the args are pairwise compatible.
     *
     * An UNPARAMETERISED reference (`Box` where `Box<T>` was declared) is NOT compatible
     * with any instantiation, in either direction. This clause used to `return 1` whenever
     * either side had no arguments, which made bare `Box` a two-way BRIDGE:
     *   `fn launder(b: Box) -> Box<string> { return b }`
     * silently converted a `Box<int>`, and reading it back as a string dereferenced the
     * integer — `check: 0 errors`, then SIGSEGV. This is Java's raw
     * types hole; Java survives it by erasing, we do not. The Langium reference rejects the
     * same program in both directions ("Class types differ"), and its arity validation
     * deliberately permits zero arguments *for inference* — so bare-ness has to be caught
     * here, in assignability, not at the declaration.
     *
     * Safe because an INFERRED instantiation carries its arguments: `new Box(42)` yields
     * `Box<int>` with nmembers == 1 (verified). So nmembers == 0 means "written bare", not
     * "not yet known". Two bare references to the same decl intern to the same pointer and
     * are caught by the identity check at the top. */
    if (from->kind == TCS_NOMINAL && to->kind == TCS_NOMINAL && from->decl == to->decl) {
        /* The rule is ASYMMETRIC. Losing the arguments is harmless; inventing them is not.
         *   Box<int> -> Box          OK   — the target simply knows less
         *   Box      -> Box<string>  NO   — this fabricates an argument out of nothing
         * Allowing both (the old `return 1`) made bare `Box` a two-way bridge. The
         * information-losing direction has to stay open because `Self` inside a generic
         * class is represented as the bare nominal: `fn withDefault(v: T) -> Self` returning
         * `new Box<T>(v)` is `Box<T> -> Box`, and is correct. */
        if (to->nmembers == 0) return !ctx || !ctx->strict_proof || from->nmembers == 0;
        if (from->nmembers == 0) return 0;
        if (from->nmembers != to->nmembers) return 0;
        if (from->decl == &tc_b_channel || from->decl == &tc_b_sender || from->decl == &tc_b_receiver || from->decl == &tc_b_inbox) {
            if (ctx && ctx->strict_proof)
                return from->nmembers == 1 && contract_storage_identity(from->members[0], to->members[0], ctx);
            return same_message_type(c, from->members[0], to->members[0]);
        }
        for (int i = 0; i < from->nmembers; i++)
            if (!garg_compatible(c, from->members[i], to->members[i], ctx)) return 0;
        return 1;
    }

    if (to->kind == TCS_NULLABLE) {                            /* T -> U?, null -> U? */
        if (from->kind == TCS_NULL) return 1;
        /* T? -> U?: compare payloads. Without this it fell into the `T? -> T needs
         * narrowing` bail, so it only worked by interned identity — which a recursive
         * struct's NOMINAL back-edge breaks. */
        if (from->kind == TCS_NULLABLE) return assignable_impl(c, from->elem, to->elem, ctx);
        return assignable_impl(c, from, to->elem, ctx);            /* T → T? on the base */
    }
    if (from->kind == TCS_NULLABLE) return 0;                   /* T? -> T needs narrowing */

    /* unions/joins (mostly generic-constraint contexts) */
    if (from->kind == TCS_UNION) {
        for (int i = 0; i < from->nmembers; i++) if (!assignable_impl(c, from->members[i], to, ctx)) return 0;
        return 1;
    }
    if (to->kind == TCS_UNION) {
        for (int i = 0; i < to->nmembers; i++) if (assignable_impl(c, from, to->members[i], ctx)) return 1;
        return 0;
    }
    if (to->kind == TCS_JOIN) {                                 /* satisfy all */
        for (int i = 0; i < to->nmembers; i++) if (!assignable_impl(c, from, to->members[i], ctx)) return 0;
        return 1;
    }
    if (from->kind == TCS_JOIN) {                               /* satisfies some */
        for (int i = 0; i < from->nmembers; i++) if (assignable_impl(c, from->members[i], to, ctx)) return 1;
        return iface_join_covers(c, from, to, ctx);
    }

    if (from->kind == TCS_ARRAY && to->kind == TCS_ARRAY)       /* element rule — see field_covariant; the empty
                                                                 * literal `[]` adapts in the checker (assignable_by_shape) */
        return field_covariant(c, from->elem, to->elem, ctx);

    if (from->kind == TCS_FUNCTION && to->kind == TCS_FUNCTION)
        return conversion_free(c, from, to, ctx);
    if (from->kind == TCS_STRUCT && to->kind == TCS_STRUCT) {
        if (ctx && ctx->strict_proof) return contract_struct_prefix(c, from, to, ctx);
        if (from->nmembers < to->nmembers) return 0;
        for (int i = 0; i < to->nmembers; i++)
            if (!field_eq(from->fnames[i], from->fnamelens[i], to->fnames[i], to->fnamelens[i]) ||
                !field_covariant(c, from->members[i], to->members[i], ctx)) return 0;
        return 1;
    }
    if (struct_like(from) && struct_like(to)) {
        tc_sem *fields_from = struct_fields(c, from), *fields_to = struct_fields(c, to);
        return fields_from && fields_to && assignable_impl(c, fields_from, fields_to, ctx);
    }
    /* arrays/tuples are invariant here: equal element/members ⇒ same interned
     * pointer ⇒ handled by the identity check above. Two numeric types never convert. */
    return 0;
}

int tc_sem_assignable(tc_sem_ctx *c, tc_sem *from, tc_sem *to) {
    if (!from->contains_const && !to->contains_const &&
        !from->contains_contract && !to->contains_contract) return assignable_impl(c, from, to, NULL);
    relation_ctx ctx; relation_ctx_init(&ctx, c);
    int result = assignable_impl(c, from, to, &ctx);
    relation_ctx_dispose(&ctx);
    return result;
}

/* ---- explanation chains (see tc_rel.h) ----------------------------------- */

typedef struct {
    char  *buf;
    size_t cap, len;
    int    frames;
    int    truncated;
} tc_expl;

static void ex_line(tc_expl *x, int depth, const char *fmt, ...) {
    if (x->frames >= TC_EXPLAIN_MAX_FRAMES) { x->truncated = 1; return; }
    if (x->len + 2 >= x->cap) { x->truncated = 1; return; }
    int n = snprintf(x->buf + x->len, x->cap - x->len, "%*s", depth * 2, "");
    if (n > 0) x->len += (size_t)n < x->cap - x->len ? (size_t)n : x->cap - x->len - 1;
    va_list ap; va_start(ap, fmt);
    n = vsnprintf(x->buf + x->len, x->cap - x->len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= x->cap - x->len) { x->len = x->cap - 1; x->truncated = 1; }
    else x->len += (size_t)n;
    if (x->len + 1 < x->cap) { x->buf[x->len++] = '\n'; x->buf[x->len] = 0; }
    else x->truncated = 1;
    x->frames++;
}

#define EX_T(t, b) do { tc_sem_to_string((t), (b), sizeof (b)); } while (0)

/* Mirrors tc_sem_assignable's structure, but only ever descends into the position that
 * actually failed. Returns 1 when it produced at least one frame. */
static int explain_rec(tc_sem_ctx *c, tc_sem *from, tc_sem *to, tc_expl *x, int depth) {
    if (!from || !to || tc_sem_assignable(c, from, to)) return 0;
    char fb[128], tb[128];

    if (tc_sem_is_const(from) && !tc_sem_is_const(to) &&
        to->kind != TCS_NULLABLE && to->kind != TCS_UNION) {
        EX_T(from, fb); EX_T(to, tb);
        ex_line(x, depth, "'%s' cannot provide mutable access required by '%s'", fb, tb);
        return 1;
    }

    if (from->kind == TCS_ARRAY && to->kind == TCS_ARRAY) {
        ex_line(x, depth, "array element:");
        if (!explain_rec(c, from->elem, to->elem, x, depth + 1)) {
            EX_T(from->elem, fb); EX_T(to->elem, tb);
            ex_line(x, depth + 1, "'%s' is not assignable to '%s'", fb, tb);
        }
        return 1;
    }

    if (from->kind == TCS_NULLABLE || to->kind == TCS_NULLABLE) {
        if (from->kind == TCS_NULLABLE && to->kind != TCS_NULLABLE) {
            EX_T(from, fb); EX_T(to, tb);
            ex_line(x, depth, "'%s' may be null but '%s' cannot — narrow first ('x!', 'x ?? d', "
                              "or a null check)", fb, tb);
            return 1;
        }
        tc_sem *fb2 = from->kind == TCS_NULLABLE ? from->elem : from;
        tc_sem *tb2 = to->kind == TCS_NULLABLE ? to->elem : to;
        ex_line(x, depth, "nullable base:");
        if (!explain_rec(c, fb2, tb2, x, depth + 1)) {
            EX_T(fb2, fb); EX_T(tb2, tb);
            ex_line(x, depth + 1, "'%s' is not assignable to '%s'", fb, tb);
        }
        return 1;
    }

    if (from->kind == TCS_STRUCT && to->kind == TCS_STRUCT) {
        for (int i = 0; i < to->nmembers; i++) {
            int present = 0;
            for (int k = 0; k < from->nmembers && !present; k++)
                present = field_eq(from->fnames[k], from->fnamelens[k], to->fnames[i], to->fnamelens[i]);
            if (!present) {
                ex_line(x, depth, "field '%.*s' is missing", to->fnamelens[i], to->fnames[i]);
                return 1;
            }
            if (i >= from->nmembers || !field_eq(from->fnames[i], from->fnamelens[i], to->fnames[i], to->fnamelens[i])) {
                if (i >= from->nmembers) {
                    ex_line(x, depth, "field '%.*s' is not among the leading fields", to->fnamelens[i], to->fnames[i]);
                    return 1;
                }
                ex_line(x, depth, "field %d is '%.*s', the target's is '%.*s': a struct fits by its leading fields, in order",
                        i + 1, from->fnamelens[i], from->fnames[i], to->fnamelens[i], to->fnames[i]);
                return 1;
            }
            if (from->members[i] == to->members[i]) continue;
            ex_line(x, depth, "field '%.*s':", to->fnamelens[i], to->fnames[i]);
            if (!explain_rec(c, from->members[i], to->members[i], x, depth + 1)) {
                EX_T(from->members[i], fb); EX_T(to->members[i], tb);
                ex_line(x, depth + 1, "'%s' is not identical to '%s': a stored field keeps its type", fb, tb);
            }
            return 1;
        }
        return 0;
    }

    if (from->kind == TCS_FUNCTION && to->kind == TCS_FUNCTION) {
        if (from->nmembers != to->nmembers || from->flag != to->flag) {
            ex_line(x, depth, "function arity or coroutine kind differs");
            return 1;
        }
        if (tc_sem_returns_new(to) && !tc_sem_returns_new(from)) {
            ex_line(x, depth, "function must promise a new result");
            return 1;
        }
        for (int i = 0; i < from->nmembers; i++) {
            int extra = tc_sem_permissions(from, i) & ~tc_sem_permissions(to, i);
            if (extra) {
                ex_line(x, depth, "parameter %d requires %s permission not promised by the function type", i + 1, extra & 1 ? "mut" : "*");
                return 1;
            }
            if (!conversion_free(c, to->members[i], from->members[i], NULL)) {
                ex_line(x, depth, "parameter %d cannot accept the promised type without conversion", i + 1);
                explain_rec(c, to->members[i], from->members[i], x, depth + 1);
                return 1;
            }
        }
        if (tc_sem_guard_type(to) &&
            (tc_sem_guard_param(from) != tc_sem_guard_param(to) ||
             !guard_implication(c, tc_sem_guard_type(from), tc_sem_guard_type(to), NULL))) {
            ex_line(x, depth, "guard parameter or claimed type does not supply the promised proposition");
            return 1;
        }
        if (!conversion_free(c, from->elem, to->elem, NULL)) {
            ex_line(x, depth, "return type cannot satisfy the promise without conversion:");
            if (!explain_rec(c, from->elem, to->elem, x, depth + 1)) {
                EX_T(from->elem, fb); EX_T(to->elem, tb);
                ex_line(x, depth + 1, "'%s' cannot fit '%s' without a runtime adapter", fb, tb);
            }
            return 1;
        }
        return 0;
    }

    if (from->kind == TCS_TUPLE && to->kind == TCS_TUPLE && from->nmembers != to->nmembers) {
        ex_line(x, depth, "tuple has %d element(s) but %d expected", from->nmembers, to->nmembers);
        return 1;
    }

    if (is_num(from->kind) && to->kind == TCS_STRING) {
        EX_T(from, fb);
        ex_line(x, depth, "'%s' is not converted to 'string' implicitly — use 'string(x)'", fb);
        return 1;
    }

    if (is_num(from->kind) && is_num(to->kind)) {
        EX_T(from, fb); EX_T(to, tb);
        ex_line(x, depth, "'%s' is not converted to '%s' implicitly — write 'x as %s'", fb, tb, tb);
        return 1;
    }

    /* An UNKNOWN on either side means the mismatch is not the interesting part — a generic
     * still to be substituted, gradual `any`, or an error already reported elsewhere. Naming
     * them would add a line that explains nothing. */
    if (from->kind == TCS_ANY || to->kind == TCS_ANY ||
        from->kind == TCS_ERROR || to->kind == TCS_ERROR ||
        from->kind == TCS_NAMED || to->kind == TCS_NAMED) return 0;

    /* BASE CASE — two types that are simply different: say WHICH.
     *
     * This used to fall through to "no structural insight", so `let n: int = "hello"` reported
     * `TCE30001: initializer does not satisfy the declared type` and named neither type. The
     * commonest error in the language was also the least informative one. Every rule added
     * since (066 bare generics, 065 invariance, 042 constructors) has a specific reason
     * worth stating rather than collapsing into "not assignable". */
    EX_T(from, fb); EX_T(to, tb);
    if (from->kind == TCS_NOMINAL && to->kind == TCS_NOMINAL && from->decl == to->decl) {
        if (from->nmembers == 0)
            ex_line(x, depth, "'%s' is written without type arguments, so it is not an "
                              "instantiation of '%s' — name the arguments explicitly", fb, tb);
        else if (!from->ctor && to->ctor)
            ex_line(x, depth, "'%s' is not known to hold the constructor '%.*s' here — narrow "
                              "with 'is', 'as!' or 'as?' first", fb, to->ctorlen, to->ctor);
        else if (from->ctor && to->ctor)
            ex_line(x, depth, "different constructors: '%.*s' vs '%.*s'",
                    from->ctorlen, from->ctor, to->ctorlen, to->ctor);
        else {
            /* Point at the argument that actually differs instead of leaving the reader to
             * diff two long names by eye — `Box<Box<int>>` vs `Box<Box<string>>` is one
             * character of signal in twenty. Recurse so a nested mismatch keeps narrowing. */
            int d = -1;
            for (int i = 0; i < from->nmembers && i < to->nmembers; i++)
                if (from->members[i] != to->members[i]) { d = i; break; }
            if (d >= 0 && from->nmembers == to->nmembers) {
                ex_line(x, depth, "'%s' vs '%s' — generic arguments are invariant; only an "
                                  "uninferred 'never' matches anything else", fb, tb);
                ex_line(x, depth + 1, "type argument %d:", d + 1);
                if (!explain_rec(c, from->members[d], to->members[d], x, depth + 2)) {
                    EX_T(from->members[d], fb); EX_T(to->members[d], tb);
                    ex_line(x, depth + 2, "'%s' vs '%s'", fb, tb);
                }
            } else {
                ex_line(x, depth, "'%s' vs '%s' — generic arguments are invariant; only an "
                                  "uninferred 'never' matches anything else", fb, tb);
            }
        }
        return 1;
    }
    ex_line(x, depth, "'%s' is not assignable to '%s'", fb, tb);
    return 1;
}

int tc_sem_explain(tc_sem_ctx *c, tc_sem *from, tc_sem *to, char *buf, size_t cap) {
    if (!buf || cap < 8) return 0;
    buf[0] = 0;
    tc_expl x = { buf, cap, 0, 0, 0 };
    explain_rec(c, from, to, &x, 0);
    if (x.truncated && x.len + 40 < cap) {
        /* Degrade loudly: say the chain was cut rather than ending mid-thought. */
        int n = snprintf(buf + x.len, cap - x.len, "  … explanation truncated here\n");
        if (n > 0) x.frames++;
    }
    return x.frames;
}

tc_sem *tc_sem_common(tc_sem_ctx *c, tc_sem *a, tc_sem *b) {
    if (a == b) return a;
    tc_sem *err = tc_sem_prim(c, TCS_ERROR);

    if (a->kind == TCS_NEVER) return b;                         /* never drops out */
    if (b->kind == TCS_NEVER) return a;
    if (a->kind == TCS_ERROR || b->kind == TCS_ERROR) return err;

    if (a->kind == TCS_NULL) return tc_sem_nullable(c, b);      /* null factors to T? */
    if (b->kind == TCS_NULL) return tc_sem_nullable(c, a);
    if (a->kind == TCS_NULLABLE || b->kind == TCS_NULLABLE) {
        tc_sem *ba = a->kind == TCS_NULLABLE ? a->elem : a;
        tc_sem *bb = b->kind == TCS_NULLABLE ? b->elem : b;
        tc_sem *e = tc_sem_common(c, ba, bb);
        return e->kind == TCS_ERROR ? err : tc_sem_nullable(c, e);
    }

    if (tc_sem_is_const(a) || tc_sem_is_const(b)) {
        tc_sem *left = tc_sem_unqual(c, tc_sem_const(c, a));
        tc_sem *right = tc_sem_unqual(c, tc_sem_const(c, b));
        tc_sem *result = tc_sem_common(c, left, right);
        return result == err ? err : tc_sem_const(c, result);
    }

    if (is_num(a->kind) && is_num(b->kind)) return err;         /* two numeric types: only identity, caught above */

    if (a->kind == TCS_STRUCT && b->kind == TCS_STRUCT) return tc_sem_struct_common_prefix(c, a, b);
    if (tc_sem_assignable(c, a, b)) return b;
    if (tc_sem_assignable(c, b, a)) return a;

    if (a->kind == TCS_FUNCTION && b->kind == TCS_FUNCTION &&    /* LUB returns covariantly; params must match */
        a->nmembers == b->nmembers && (a->flag == b->flag)) {
        for (int i = 0; i < a->nmembers; i++) if (a->members[i] != b->members[i]) return err;
        tc_sem *rt = tc_sem_common(c, a->elem, b->elem);
        if (rt->kind == TCS_ERROR || !conversion_free(c, a->elem, rt, NULL) ||
            !conversion_free(c, b->elem, rt, NULL)) return err;
        int has_mut = 0;
        for (int i = 0; i < a->nmembers; i++) has_mut |= tc_sem_permissions(a, i) | tc_sem_permissions(b, i);
        uint8_t *permissions = has_mut ? malloc((size_t)a->nmembers) : NULL;
        if (has_mut && !permissions) abort();
        if (permissions) for (int i = 0; i < a->nmembers; i++)
            permissions[i] = tc_sem_permissions(a, i) | tc_sem_permissions(b, i);
        int guard_param = -1;
        tc_sem *claim = NULL;
        if (tc_sem_guard_type(a) && tc_sem_guard_type(b) &&
            tc_sem_guard_param(a) == tc_sem_guard_param(b)) {
            tc_sem *common_claim = tc_sem_common(c, tc_sem_guard_type(a), tc_sem_guard_type(b));
            if (common_claim != err && guard_implication(c, tc_sem_guard_type(a), common_claim, NULL) &&
                guard_implication(c, tc_sem_guard_type(b), common_claim, NULL)) {
                guard_param = tc_sem_guard_param(a); claim = common_claim;
            }
        }
        tc_sem *result = tc_sem_function_effects(c, a->members, a->nmembers, rt, a->flag,
                                                  permissions, guard_param, claim, tc_sem_returns_new(a) && tc_sem_returns_new(b));
        free(permissions);
        return tc_sem_assignable(c, a, result) && tc_sem_assignable(c, b, result) ? result : err;
    }
    if (struct_like(a) && struct_like(b)) {
        tc_sem *left = struct_fields(c, a), *right = struct_fields(c, b);
        if (left && right) return tc_sem_struct_common_prefix(c, left, right);
    }
    /* Two constructors of ONE variant. Different constructors widen to the variant itself —
     * `[Instr.Move(…), Instr.Add(…), Instr.Halt()]` is an `Instr[]`, not an `Instr.Move[]`.
     * Without this the array literal took its FIRST element's constructor type and the call
     * `validateProgram(prog, …)` then failed to match `fn(Instr[], uint)`. Regression from
     * introducing constructor types; caught by var_035_register_machine_lite, which
     * this LUB had been silently mistyping. Same constructor keeps its tag and LUBs its
     * arguments (`Result.Ok<int,never>` + `Result.Ok<never,string>` → `Result.Ok<int,string>`). */
    if (a->kind == TCS_NOMINAL && b->kind == TCS_NOMINAL && a->decl == b->decl &&
        (a->ctor || b->ctor) && a->nmembers == b->nmembers) {
        int samec = a->ctor && b->ctor && a->ctorlen == b->ctorlen &&
                    memcmp(a->ctor, b->ctor, (size_t)a->ctorlen) == 0;
        tc_sem *args[16]; int n = a->nmembers > 16 ? 16 : a->nmembers;
        for (int i = 0; i < n; i++) {
            if (a->members[i]->kind != TCS_NEVER && b->members[i]->kind != TCS_NEVER &&
                !invariant_qualifications(c, a->members[i], b->members[i], NULL)) return err;
            args[i] = tc_sem_common(c, a->members[i], b->members[i]);
            if (args[i]->kind == TCS_ERROR) return err;
        }
        return samec ? tc_sem_vctor(c, a->decl, a->name, a->namelen, args, n, a->ctor, a->ctorlen)
                     : tc_sem_nominal_g(c, a->decl, a->name, a->namelen, args, n);
    }
    if (a->kind == TCS_NOMINAL && b->kind == TCS_NOMINAL && a->decl == b->decl &&
        a->nmembers == b->nmembers && a->nmembers > 0) {        /* same generic nominal: LUB args pairwise
                                                                 * (`Result<int,never>` + `Result<never,string>` → `Result<int,string>`) */
        /* Existing channel storage cannot acquire a widened message type. Equal
         * payloads and valid directional views already joined by assignability. */
        if (a->decl == &tc_b_channel || a->decl == &tc_b_sender ||
            a->decl == &tc_b_receiver || a->decl == &tc_b_inbox) return err;
        tc_sem *args[16]; int n = a->nmembers > 16 ? 16 : a->nmembers;
        for (int i = 0; i < n; i++) {
            if (a->members[i]->kind != TCS_NEVER && b->members[i]->kind != TCS_NEVER &&
                !invariant_qualifications(c, a->members[i], b->members[i], NULL)) return err;
            args[i] = tc_sem_common(c, a->members[i], b->members[i]);
            if (args[i]->kind == TCS_ERROR) return err;
        }
        return tc_sem_nominal_g(c, a->decl, a->name, a->namelen, args, n);
    }
    return err;                                                 /* no common type — never a value union */
}
