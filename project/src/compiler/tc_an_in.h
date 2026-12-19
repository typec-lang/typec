#ifndef TC_AN_IN_H
#define TC_AN_IN_H

#include <stdlib.h>
#include <string.h>

#include "tc_an.h"

#define AN_DEPTH        3
#define AN_MAX_OBJECTS  32768
#define AN_MAX_NESTED   12
#define AN_MAX_ROUNDS   48
#define AN_MAX_HANDED   4096
#define AN_DIRECT_THROUGH_STORAGE 0
#define AN_ORIGIN_GROUP (-3)
#define AN_SITE_QUERY   (INT32_MIN + 64)
#define AN_SITE_START   (INT32_MIN + 65)
#define AN_SITE_HANDED  (INT32_MIN + 66)
#define AN_SITE_CAPTURE (INT32_MIN + 67)
#define AN_SITE_CONST   (INT32_MIN + 68)

typedef uint32_t an_ref;

enum { AN_CONST = 1, AN_DIRECT = 2, AN_KEPT = 4, AN_LOOSE = 8, AN_MARKS = 15, AN_SURE = AN_DIRECT };

static inline uint32_t an_obj_of(an_ref r) { return r >> 4; }
static inline an_ref an_mk(uint32_t obj, uint32_t marks) { return obj << 4 | marks; }

typedef struct an_set { uint32_t at, n; } an_set;

typedef enum an_kind { AN_K_UNKNOWN, AN_K_INPUT, AN_K_PART, AN_K_REST, AN_K_GIVEN, AN_K_GLOBAL, AN_K_MADE } an_kind;

enum {
    AN_F_HANDLE = 1 << 0,
    AN_F_BLOB  = 1 << 1,
    AN_F_FN    = 1 << 2,
    AN_F_CORO  = 1 << 3,
    AN_F_KEEP  = 1 << 4,
    AN_F_MANY  = 1 << 4,   /* in a node of the facts, where KEEP has no meaning: the node stands for several objects */
    AN_F_COPY  = 1 << 5,
    AN_F_NONE  = 1 << 6,
    AN_F_HELD  = 1 << 7
};

/* INPUT a=slot | PART a=holder b=part | REST a=root | GIVEN a=site b=origin idx=result
 * GLOBAL a=global | MADE a=site b=origin idx=result fn=body, or -2 - contract */
typedef struct an_obj { uint8_t kind, flags, depth, idx; int32_t a, b, fn; } an_obj;

enum {
    AN_P_ELEMENT = 0, AN_P_ANY = 1, AN_P_HELD = 2, AN_P_COROFN = 3, AN_P_SELF = 4, AN_P_FIELDS = 5, AN_P_RESULT = 6, AN_P_OWNED = 7, AN_P_KEPT = 8,
    AN_P_PAYLOAD = 16, AN_P_ARG = 0x2000, AN_P_CAPTURE = 0x4000, AN_P_FIELD = 0x10000
};

static inline int an_part_inner(uint32_t part) { return part == AN_P_COROFN || part == AN_P_KEPT || (part >= AN_P_ARG && part < AN_P_FIELD); }

enum { AN_E_OPEN = 1, AN_E_SURE = 2, AN_E_CHANGED = 4, AN_E_ADD = 8, AN_E_NONE = 16, AN_E_STORED = 32 };   /* NONE: a store of no object into a field of an object the body did not make */

enum { AN_BUT_REST = 1, AN_BUT_WHOLE = 2 };

typedef struct an_source { uint32_t obj; an_set from; } an_source;
typedef struct an_edge { uint32_t obj, part; an_set to; uint32_t next, flags; } an_edge;

typedef struct an_far { an_set held, nearby, roots, coarse; } an_far;

typedef struct an_run_edge { uint64_t key; uint32_t run; an_edge edge; } an_run_edge;
typedef struct an_index { uint32_t *slot, cap, live, gen; } an_index;

typedef struct an_memo { uint64_t key; uint32_t grow, res, nres; int body; } an_memo;

typedef struct an_state { uint32_t at; int dead; } an_state;

enum { RETAIN_RUN = 1, RETAIN_CONTENTS = 2, RETAIN_WRITE = 4, RETAIN_CALL = 8, RETAIN_USE = 16, RETAIN_STORE = 32, RETAIN_GUARD = 64 };

typedef struct an_retained { uint32_t obj, mode; int type; } an_retained;

typedef struct an_reach_query { an_set from, result; int data; } an_reach_query;
typedef struct an_retention { uint64_t key; an_set objects, protected; uint32_t mode; int type; an_set targets, guard, access; uint32_t args, nargs; uint64_t mask; } an_retention;

typedef struct an_frame { int op; an_state brk, cont; } an_frame;

typedef struct an_run { int32_t site, origin; an_set fn; uint32_t args, nargs, nres, type; uint64_t mask; uint32_t owner, several, unseen, path, resume, repeated, stores, nstores; } an_run;

enum { AN_NEED_CALLED, AN_NEED_INDIRECT, AN_NEED_INDIRECT_RUN, AN_NEED_SHARED_WRITE, AN_NEED_SHARED_RUN };

typedef struct an_need { uint32_t kind, p, w, args, nargs; uint64_t mask; } an_need;

typedef struct an_qrun { uint32_t obj, args, nargs; uint64_t mask; int type; } an_qrun;

enum {
    AN_FACT_READY   = 1 << 0,
    AN_FACT_UNKNOWN = 1 << 1,   /* it writes an object of unknown origin, or runs code that is not known */
    AN_FACT_STRICT  = 1 << 2,   /* a limit was reached: callers judge it as an unknown target */
    AN_FACT_BREAKS  = 1 << 3,   /* a checked copy whose operator writes its receiver or its operand */
    AN_FACT_GIVES   = 1 << 4,   /* it gives an outside object to a process, ended or not */
    AN_FACT_MAKES   = 1 << 5,   /* a node of its facts is a made object */
    AN_FACT_ALIAS   = 1 << 7,
    AN_FACT_HANDS   = 1 << 6    /* a generic body hands a value of an open type, maybe what a parameter gave, to code that is not known */
};

enum { AN_SH_MAYBE = 1 };

enum { AN_SH_LOCAL = 1 << 0, AN_SH_FROZEN = 1 << 1, AN_SH_SURE = 1 << 2, AN_SH_OWNER = 1 << 3 };

typedef struct an_share {
    int32_t site, origin;
    an_set roots, reach;
    uint32_t line, col, flags, grow, handle, exits, sure;
} an_share;

typedef struct an_left { an_set roots; uint32_t flags, line; int32_t site, origin; uint32_t handle; } an_left;

typedef struct an_start { int body, global; uint32_t rec, path, npath, line; } an_start;

typedef struct an_facts {
    uint32_t nodes, nnodes;
    uint32_t edges, nedges;
    uint32_t results, nresults;
    uint32_t runs, nruns;
    uint32_t needs, nneeds;
    uint32_t lefts, nlefts;
    uint32_t exacts, nexacts;
    uint32_t retention, nretention;
    an_set writes, swrites, owrites, okeeps, gives, transfers, local_flow, fresh;
    uint32_t flags;
} an_facts;

#define AN_VEC(T) struct { T *at; uint32_t n, cap; }

void *an_grow(void *at, uint32_t *cap, uint32_t need, size_t size);

#define AN_ROOM(v, k) ((v).n + (uint32_t)(k) > (v).cap ? (void)((v).at = an_grow((v).at, &(v).cap, (v).n + (uint32_t)(k), sizeof *(v).at)) : (void)0)
#define AN_PUSH(v, x) (AN_ROOM(v, 1), (v).at[(v).n++] = (x))

typedef struct an_via {
    const char *name; int namelen;
    const tc_op *at;
    const tc_op *arg;
    int role;
    int typed;
    uint32_t line, col;
} an_via;

enum { AN_ROLE_RECEIVER, AN_ROLE_ARGUMENT, AN_ROLE_CAPTURE, AN_ROLE_OTHER };

typedef struct an_site {
    const tc_op *o;
    int at;
    const int32_t *values;
    const char *name; int namelen;
    uint64_t mut;
    int constrained;
    int type;
    uint32_t salt;
    int32_t held;
    int keyall;
    int several;
    int instances;                        /* the resumed instance is one id for several instances */
    int resume;
    int repeated;
    const an_run *pending;
    uint32_t pending_map;
    struct an_mapped *pending_memo;
    const tc_type *flow_type;
} an_site;

static inline int32_t an_held_key(uint32_t inst) { return INT32_MIN / 2 - (int32_t)inst; }
static inline uint32_t an_held_inst(int32_t key) { return (uint32_t)(INT32_MIN / 2 - key); }

typedef struct an_effects { an_set writes; uint32_t qfirst, qn, need, stores, limited, captures, qualified, grant; } an_effects;

typedef struct an_qmemo { uint64_t key; uint32_t grow; int body; uint32_t scope; an_set writes; uint32_t need, qfrom, qto, res, nres, limited, grant; } an_qmemo;

enum { AN_IN_PARENT, AN_IN_CHILD, AN_IN_OWNER };

enum { AN_OP_LOOP = 1, AN_OP_SURE = 2 };

typedef struct an_level { int body, nargs, query; uint32_t fn, args; an_set recv; } an_level;

enum { AN_DEFERRED_SLOTS = 8 };

typedef struct an_walk {
    struct tc_an *an;
    const tc_ops *p;
    const tc_ops_body *b;
    int body, report, nested, loops;
    an_level applying[AN_MAX_NESTED + 1];
    const int32_t *partid;
    AN_VEC(uint32_t) refs, tmp, tmp2, work, sorted;
    AN_VEC(an_obj) objs;
    AN_VEC(uint32_t) efirst;
    AN_VEC(an_edge) edges;
    uint32_t *ohash, ocap, *ehash, ecap;
    uint32_t *seen, seencap, epoch;
    uint32_t *once, oncecap, onceepoch;
    an_set *val; int32_t *def; uint32_t valcap;
    an_set *cur, *init; uint32_t slotcap;
    AN_VEC(int) previous_yield;
    int dead;
    AN_VEC(an_set) states, results, sets;
    AN_VEC(an_frame) frames;
    AN_VEC(an_run) runs;
    AN_VEC(an_run_edge) runstores;
    an_index store_index;
    AN_VEC(uint32_t) writable_edges;
    AN_VEC(an_source) result_sources;
    AN_VEC(an_set) runargs, kept;
    AN_VEC(an_memo) memo;
    an_index mindex, qindex;
    AN_VEC(an_need) needs;
    AN_VEC(an_set) needargs, qargs;
    AN_VEC(an_qrun) qruns;
    AN_VEC(an_qmemo) qmemo;
    AN_VEC(an_set) qkept;
    uint32_t qscope, qscopes;
    an_set writes, swrites, owrites, okeeps, gave, given, transfers, local_flow;
    uint32_t flags, grow, fold, own_handle;
    an_far far_sets; uint64_t far_map, maps; uint32_t far_root; int32_t far_first;
    AN_VEC(an_share) shares;
    AN_VEC(uint32_t) left;
    uint32_t *stamp, stampcap, sepoch, stamped, stampgrow, exits;
    int nst, in, rec, quiet, maybe, unsure, pushing, vague, ran;
    AN_VEC(uint32_t) xs; uint32_t xgen;
    an_set xout; int xout_any;
    an_set named;
    AN_VEC(uint8_t) more;
    AN_VEC(uint32_t) param_of;
    AN_VEC(uint32_t) stash;
    AN_VEC(an_retained) retained;
    AN_VEC(an_retention) retention;
    AN_VEC(an_set) retention_args;
    AN_VEC(uint32_t) input_edges;
    int retention_access;
    an_index retention_index;
    uint32_t retention_heads[64];
    AN_VEC(uint32_t) retention_next;
    AN_VEC(an_reach_query) reach_queries;
    struct an_access_cache *access_cache;
    struct an_far_query *far_queries;
    struct an_read_cache *mapped_reads;
    uint32_t reach_grow;
    uint32_t boundary_grow;
    AN_VEC(an_retention) boundaries;
    uint32_t some_param;
    AN_VEC(uint32_t) alias_separate;
    AN_VEC(uint32_t) aliases;
    struct alias_deferred *deferred[AN_DEFERRED_SLOTS];
    const void *alias_context;
    uint32_t alias_depth, *alias_budget;
    int alias_check, alias_error;
    int blind;                            /* inside a resume, a run or a query: no read through the exact map */
    AN_VEC(uint32_t) nones;        /* pairs (object, part): a field of an outside object was given no object */                 /* per object: AN_M_* */
    AN_VEC(uint32_t) madeby; uint32_t apps;   /* per object: the application and the callee node that last gave it */
    AN_VEC(uint8_t) opf;
    const tc_op *in_at;
} an_walk;

#define AN_EXACT_MAX 32
/* More about an object than its flags hold. NAMED: it is held by a part of some object, or was given
 * to code this body does not see, so another reference may name it. SEVERAL: two objects of a callee
 * were given this one id at one call, so it is not one object. */
enum { AN_M_NAMED = 1, AN_M_SEVERAL = 2, AN_M_RETAINED = 4, AN_M_CONTENTS = 8 };
#define AN_NO_REF UINT32_MAX
#define AN_EMPTY_REF (UINT32_MAX - 1)

/* What an application or a query was computed with: the lasting data and the exact map. */
static inline uint32_t an_stamp(const an_walk *w) { return w->grow + w->xgen; }

typedef struct an_name { const char *s; int len; } an_name;

typedef struct an_pair { uint32_t from, to; int8_t answer; } an_pair;

void an_print_facts(const tc_an *an, const char *skip_prefix, FILE *out);

struct tc_an {
    const tc_ops *p;
    tc_arena arena;
    an_facts *facts;
    AN_VEC(an_obj) fnodes;
    AN_VEC(an_edge) fedges;
    AN_VEC(uint32_t) frefs;
    AN_VEC(an_set) fsets;
    AN_VEC(uint32_t) fexacts;
    AN_VEC(an_run) fruns;
    AN_VEC(an_retention) fretention;
    AN_VEC(an_need) fneeds;
    AN_VEC(an_left) flefts;
    uint32_t *opbase;
    uint8_t *judged, *constrained;
    uint8_t *writers, *writers_next;
    uint32_t *wrote;
    int32_t **partids;
    uint32_t *gfnpart;
    uint32_t *pubfirst, *pubs;
    uint8_t *generic;
    uint32_t *mfirst, *mbodies, mcount, *onfirst, *bseen, bepoch;
    AN_VEC(uint32_t) onames;
    AN_VEC(an_start) starts;
    AN_VEC(uint32_t) spath;
    int *group;
    an_name *names; uint32_t *namehash, nnames, namecap, namehcap;
    an_pair *pairs; uint32_t pcap, npairs;
    uint32_t *tseen, tepoch;
    AN_VEC(tc_an_diag) diags;
    tc_an_stats stats;
    uint8_t *live;
    int restart, skipped;
    int asked, solving;
    an_walk w;
};

/* tc_an_state.c */
an_set   an_seal(an_walk *w, uint32_t mark);
an_set   an_one(an_walk *w, an_ref r);
an_set   an_union(an_walk *w, an_set a, an_set b);
an_set   an_marked(an_walk *w, an_set s, uint32_t add, uint32_t drop);
an_set   an_without(an_walk *w, an_set s, uint32_t mark);
an_set   an_placed(an_walk *w, an_set s);
int      an_subset(const an_walk *w, an_set a, an_set b);
uint32_t an_object(an_walk *w, int kind, int32_t a, int32_t b, int idx);
uint32_t an_made(an_walk *w, int site, int32_t origin, int idx, int flags);
uint32_t an_root(const an_walk *w, uint32_t obj);
int      an_of_global(const an_walk *w, uint32_t obj);
uint32_t an_part(an_walk *w, uint32_t obj, uint32_t part);
const an_edge *an_edge_of(const an_walk *w, uint32_t obj, uint32_t part);
void     an_hold(an_walk *w, uint32_t obj, uint32_t part, an_set v, uint32_t flags);
an_set   an_read(an_walk *w, an_set v, uint32_t part);
an_set   an_read_value(an_walk *w, an_set v, uint32_t part);
an_set   an_reach(an_walk *w, an_set from);
an_set   an_reach_all(an_walk *w, an_set from);
an_set   an_reach_stored(an_walk *w, an_set from);
an_set   an_reach_data(an_walk *w, an_set from);
an_set   an_reach_but(an_walk *w, an_set from, an_set stops, int how);
an_ref   an_exact_get(const an_walk *w, uint32_t obj, uint32_t part);
void     an_exact_set(an_walk *w, uint32_t obj, uint32_t part, an_ref r);
void     an_exact_drop(an_walk *w, uint32_t obj, uint32_t part);
void     an_exact_clear(an_walk *w);
void     an_exact_drop_reach(an_walk *w, an_set roots);
void     an_exact_leave(an_walk *w);
uint8_t  an_more(const an_walk *w, uint32_t obj);
void     an_more_set(an_walk *w, uint32_t obj, uint8_t bits);
void     an_named_reach(an_walk *w, an_set roots);
void     an_made_by(an_walk *w, uint32_t obj, uint32_t node);
void     an_exact_drop_made(an_walk *w, int from, int to);
int      an_made_between(const an_walk *w, uint32_t obj, int from, int to);
void     an_exact_put(an_walk *w, an_ref target, uint32_t part, an_ref value);
an_set   an_exact_join(an_walk *w, an_set a, an_set b);
an_set   an_reach_sure(an_walk *w, an_set from);
an_set   an_reach_sure_data(an_walk *w, an_set from);
an_set   an_reach_sure_but(an_walk *w, an_set from, an_set stops);
an_set   an_sure_of(an_walk *w, an_set v);
int      an_one_object(const an_walk *w, uint32_t obj);
int      an_many(const an_walk *w, an_ref r);
an_far   an_far_of(an_walk *w, an_set from, int32_t first);
an_set   an_beyond(an_walk *w, an_far sets, int32_t first, uint32_t part);
uint32_t an_rest(an_walk *w, uint32_t root, int32_t first, uint32_t last);
void     an_walk_begin(an_walk *w, struct tc_an *an, int body, int report);
void     an_walk_free(an_walk *w);
void     an_index_clear(an_index *x);
uint32_t an_index_find(const an_index *x, const void *base, size_t stride, uint32_t n, uint64_t key);
void     an_index_put(an_index *x, const void *base, size_t stride, uint32_t n, uint64_t key);
int      an_slot_protected(const tc_ops *p, int body, int slot, int *pure_body);
uint32_t an_origin(const an_walk *w, int op);

/* tc_an_walk.c */
void     an_walk_body(an_walk *w);
an_set   an_value(const an_walk *w, int v);
uint32_t an_args(an_walk *w, const tc_op *o, int *n);

/* tc_an_calls.c */
void     an_call(an_walk *w, int at);
void     an_run_op(an_walk *w, int at);
void     an_resume(an_walk *w, int at);
void     an_makecoro(an_walk *w, int at);
int      an_covering(const tc_ops_contract *c, int k);
int      an_apply(an_walk *w, const an_site *s, int body, an_set recv, uint32_t args, int nargs, an_ref fn, int has_fn, uint32_t res, int nres);
void     an_memo_clear(an_walk *w);
int      an_covered(const an_walk *w, int body, uint32_t fn, an_set recv, uint32_t args, int nargs, int query);
void     an_enter(an_walk *w, int body, uint32_t fn, an_set recv, uint32_t args, int nargs, int query);
void     an_run_set(an_walk *w, const an_site *s, int32_t origin, an_set fns, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres);
uint32_t an_room(an_walk *w, int n);
void     an_gain(an_walk *w, uint32_t res, int k, an_set v);
an_set   an_map_set(an_walk *w, uint32_t map, an_set s);
an_set   an_map_sure(an_walk *w, uint32_t map, an_set s, int mode);
void     an_map_node(an_walk *w, const an_site *s, int body, const an_facts *f, uint32_t map, uint32_t i, an_set recv, uint32_t args, int nargs, an_ref fn,
                     int has_fn);
an_set   an_map_edges(an_walk *w, const an_site *s, const tc_ops_body *t, const an_facts *f, uint32_t map, int made, int check);
int      an_given_rooted(const an_obj *nodes, uint32_t i);
int      an_alias_input(const tc_ops_body *b, const an_obj *nodes, uint32_t n);
void     an_run_store(an_walk *w, an_run *run, an_edge edge);
int      an_fill_given(an_walk *w, const an_facts *f, uint32_t map, const an_run *run, uint32_t res);
int      an_remap(an_walk *w, const an_site *s, int body, const an_facts *f, uint32_t map);
void     an_remap_unknown(an_walk *w, const an_facts *f, uint32_t map);
int      an_held_run(const an_facts *f, const an_obj *nodes, const an_run *run);
uint32_t an_salted(int32_t origin, uint32_t salt);
void an_none(an_walk *w, uint32_t obj, uint32_t part);
uint32_t an_run_salt(const an_run *run);
int an_several_above(const an_walk *w, uint32_t obj);
int an_stores_outside(const struct tc_an *an, const an_facts *f);

/* tc_an_effects.c */
an_effects an_effects_captures(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask);
an_effects an_effects_of(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask);
an_effects an_effects_given(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres);
an_effects an_effects_const(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres);

/* tc_an_share.c */
an_set   an_records(const an_walk *w);
an_set   an_records_join(an_walk *w, an_set a, an_set b);
uint32_t an_share_start(an_walk *w, int32_t site, int32_t origin, an_set roots, uint32_t line, uint32_t col, uint32_t flags);
void     an_share_write(an_walk *w, const tc_op *o, an_set v, const an_via *via);
void     an_share_run(an_walk *w, an_set fns, uint32_t args, int nargs, uint64_t mask);
void     an_share_gives(an_walk *w, uint32_t facts);
void     an_share_given(an_walk *w, an_set v);
void     an_share_settle(an_walk *w);
void     an_swrite(an_walk *w, const tc_op *o, an_set v, const an_via *via);
void     an_share_keep(an_walk *w, int32_t site, int32_t origin, an_set roots, uint32_t line, uint32_t flags, an_set handle);
void     an_share_holder(an_walk *w, uint32_t r, an_set handle);
void     an_share_leave(an_walk *w);
int      an_share_sure(const an_walk *w, uint32_t r);
void     an_share_end(an_walk *w, uint32_t r);
void     an_share_loosen(an_walk *w, uint32_t r);
void     an_share_need(an_walk *w, const an_via *via, const an_need *need, an_set p, an_set wr, uint32_t args);
void     an_transfer(an_walk *w, an_set v);
void     an_share_gave(an_walk *w, an_set v);
void     an_share_inbound(an_walk *w, an_set v);
void     an_share_own_payload(an_walk *w, an_set roots, const tc_op *o);
int      an_share_need_hit(an_walk *w, const an_need *need, an_set p, an_set wr, uint32_t args);
void     an_spawn(an_walk *w, int at);
void     an_await(an_walk *w, int at);
void     an_awaitall(an_walk *w, int at);
void     an_ask(an_walk *w, int at);
void     an_owner_process(an_walk *w, int at);
void     an_starts_take(an_walk *w);
void     an_starts_begin(an_walk *w);

/* tc_an.c */
int      an_ready(an_walk *w, int body);
int      an_writers(struct tc_an *an, int type);
int      an_type_reaches(struct tc_an *an, int from, int to);
int      an_type_may_be(const struct tc_an *an, int a, int b);
int      an_type_writes(struct tc_an *an, int from, int to);
int      an_type_gives(struct tc_an *an, int from, int to);
int      an_type_holds(struct tc_an *an, int type, int kind);
#define AN_SOME_PARAM UINT32_MAX
uint32_t an_from_param(const an_walk *w, uint32_t obj);
uint32_t an_some_param(const an_walk *w);
void     an_say_given(an_walk *w, const tc_op *o, uint32_t slot, const an_via *via);
uint32_t an_param_of(const an_walk *w, uint32_t obj);
void     an_param_mark(an_walk *w, uint32_t obj, uint32_t slot);
uint64_t an_mask(const tc_ops_body *b, uint32_t ref);
uint32_t an_op_names(struct tc_an *an, int body, uint32_t *count);
int      an_type_owners(struct tc_an *an, const int *types, int n, const void **decls, int *nd, int cap, int *proto);

typedef struct alias_fact_mark { uint32_t nodes, edges, refs, sets, runs, needs, lefts, exacts, retention; } alias_fact_mark;
alias_fact_mark an_alias_mark(const struct tc_an *an);
void     an_alias_reset(struct tc_an *an, alias_fact_mark mark);
uint32_t an_hidden_grant(an_walk *w, an_set v, int type);
int      an_capture_granted(const struct tc_an *an, int body, uint32_t capture, unsigned depth);
int      an_alias_facts(an_walk *w, const an_site *s, int body, const an_facts *facts, an_set recv,
                        uint32_t args, int nargs, an_ref fn, int has_fn, an_facts *out);

/* tc_an_checks.c */
an_set   an_written(an_walk *w, an_set v);
void     an_write(an_walk *w, const tc_op *o, an_set v, const an_via *via);
void     an_closure_check(an_walk *w, const tc_op *o, uint32_t obj);
void     an_store(an_walk *w, const tc_op *o, an_set target, uint32_t part, an_set v);
void     an_escape(an_walk *w, an_set v, const an_via *via, const tc_op *at);
void     an_publish(an_walk *w, const tc_op *o);
void     an_need_check(an_walk *w, const an_via *via, const an_need *need, an_set p, an_set wr, uint32_t args);
void     an_need_add(an_walk *w, uint32_t kind, uint32_t p, uint32_t wr, uint32_t args, uint32_t nargs, uint64_t mask);
void     an_indirect_needs(an_walk *w, uint32_t kind, uint32_t obj, int own);

/* tc_an_facts.c */
void     an_facts_take(an_walk *w, an_facts *out);
void     an_facts_join(an_walk *w, const an_facts *old);
void an_retention_note(an_walk *w, an_set objects, an_set protected, uint32_t mode, int type);
an_retention an_retention_mapped(an_walk *w, uint32_t map, an_retention event);
int an_retention_active(an_walk *w, const an_retention *event);
void an_retention_event(an_walk *w, an_retention e);
int      an_facts_same(const struct tc_an *an, const an_facts *a, const an_facts *b);
const an_obj *an_fact_node(const struct tc_an *an, const an_facts *f, uint32_t i);
int      an_fact_holds(const struct tc_an *an, const an_facts *f, int body, uint32_t node);

/* tc_an_report.c */
void     an_say(an_walk *w, uint32_t line, uint32_t col, tc_rule rule, const char *fmt, ...);
uint32_t an_intern(struct tc_an *an, const char *s, int len);
void     an_report_sort(struct tc_an *an);

#endif
