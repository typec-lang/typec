#ifndef TC_OPS_IN_H
#define TC_OPS_IN_H

#include "tc_chk.h"
#include "tc_ops.h"

typedef struct ops_bind { const char *name; int len; int slot; const void *key; } ops_bind;

typedef struct ops_join { int first, n; const tc_sem *t; } ops_join;

typedef struct ops_target { int part; uint32_t ref; const tc_param *params; int nparams; } ops_target;

typedef struct ops_slots { tc_ops_slot *at; int n, cap; } ops_slots;

typedef struct ops_vals { int32_t *types; int ntypes, captypes; uint64_t *masks; int nmasks, capmasks; } ops_vals;

typedef struct ops_ctx {
    struct ops_ctx *up;
    int body, depth;
    int op0, pool0, bind0, name0;
    int nvalues;
    int loop, block;
    ops_join *result;
    int self_outer;
    const tc_param *params; int nparams;
    const tc_decl *decl, *owner, *impl;
    const tc_type *binding;
    const tc_method *method;
} ops_ctx;

typedef struct ops_lower {
    tc_check *cc;
    tc_ops *p;
    FILE *report;
    tc_op *ops; int nops, capops;
    int32_t *pool; int npool, cappool;
    ops_bind *binds; int nbinds, capbinds;
    tc_ops_name *names; int nnames, capnames;
    int32_t *tmp; int ntmp, captmp;
    ops_slots *slots; int nslots;
    ops_vals *frames;
    const void **keys, **keys2; int32_t *vals; size_t mapcap, mapn;
    ops_ctx *cur;
} ops_lower;

extern const char ops_this[];
extern const tc_sem ops_void;

static inline int ops_is_pack(int v) { return v < TC_OPS_NONE; }

int    ops_plain(const tc_sem *t);
tc_sem *ops_bare(ops_lower *L, const tc_sem *t);
int    ops_builtin_holder(const tc_sem *t);
const tc_decl *ops_type_decl(const tc_sem *t, int kind);

void   ops_unhandled(ops_lower *L, const char *node, const char *form, uint32_t line);

tc_op *ops_emit(ops_lower *L, tc_op_kind kind, uint32_t line, uint32_t col);
int    ops_value(ops_lower *L);
int    ops_result(ops_lower *L, tc_op *o, const tc_sem *t);
int    ops_name(ops_lower *L, const char *s, int len);

int    ops_mark(ops_lower *L);
void   ops_push(ops_lower *L, int v);
int    ops_list(ops_lower *L, int mark);
int    ops_pack(ops_lower *L, int mark);
int    ops_pack_n(ops_lower *L, int v);
int    ops_pack_at(ops_lower *L, int v, int k);
int    ops_part(ops_lower *L, int v, int k);

int    ops_slot(ops_lower *L, int kind, const char *name, int len, int flags, uint32_t line);
void   ops_bind_name(ops_lower *L, const char *name, int len, int slot, const void *key);
int    ops_find(ops_lower *L, const char *name, int len, const void *key);
int    ops_get(ops_lower *L, int slot, uint32_t line, uint32_t col);
void   ops_set(ops_lower *L, int slot, int v, uint32_t line, uint32_t col);
void   ops_clear(ops_lower *L, int slot, uint32_t line, uint32_t col);
int    ops_basic_type(const tc_type *t);
int    ops_declare(ops_lower *L, const char *name, int len, int flags, int v, uint32_t line, uint32_t col);

ops_join ops_join_new(ops_lower *L, const tc_sem *t);
void   ops_join_set(ops_lower *L, const ops_join *j, int v, uint32_t line, uint32_t col);
int    ops_join_get(ops_lower *L, const ops_join *j, uint32_t line, uint32_t col);

int    ops_open(ops_lower *L, tc_op_kind kind, uint32_t line, uint32_t col);
void   ops_next(ops_lower *L, int open, tc_op_kind kind);
void   ops_close(ops_lower *L, int open);

void   ops_map_put(ops_lower *L, const void *key, int value);
int    ops_map_get(const ops_lower *L, const void *key);
void   ops_map_put2(ops_lower *L, const void *key, const void *key2, int value);
int    ops_map_get2(const ops_lower *L, const void *key, const void *key2);
void   ops_target_used(ops_lower *L, tc_op *o);
const tc_attr *ops_attr(ops_lower *L, const tc_sem *holder, const char *name, int len, int is_static);
int    ops_contract(ops_lower *L, int kind, const tc_decl *owner, const tc_method *method, const tc_decl *fn, const tc_sem *iface);

void   *ops_grow(void *at, int *cap, size_t size, int need);
int    ops_type(ops_lower *L, const tc_sem *t);
void   ops_typed(ops_lower *L, int v, const tc_sem *t);
uint32_t ops_mask(ops_lower *L, uint64_t mask);
void   ops_types_finish(ops_lower *L);
void   ops_publish(ops_lower *L, int g, int v, uint32_t line, uint32_t col);

int    ops_literal(const tc_expr *e);
int    ops_function(ops_lower *L, int kind, int flags, const tc_decl *d, const tc_expr *lambda, const tc_param *def, const tc_decl *of, int self_outer);
int    ops_makefn(ops_lower *L, int body, uint32_t line, uint32_t col);
void   ops_return(ops_lower *L, int v, uint32_t line, uint32_t col);
void   ops_defaults(ops_lower *L, const tc_param *ps, int n, int owner);

int    ops_expr(ops_lower *L, tc_expr *e);
int    ops_base(ops_lower *L, tc_expr *e, int *open);
int    ops_is_value(ops_lower *L, const tc_expr *e);
int    ops_make(ops_lower *L, const tc_expr *e, int kind, int mark, int ref);
void   ops_open_branch(ops_lower *L, const tc_expr *e, int *open);
int    ops_read(ops_lower *L, int v, int part, int ref, const tc_sem *t, const tc_expr *at);
int    ops_field(ops_lower *L, int v, const tc_sem *holder, const char *name, int len, const tc_sem *t, const tc_expr *at);
void   ops_write(ops_lower *L, const tc_expr *at, int target);
void   ops_store(ops_lower *L, int target, int part, int ref, int v, const tc_expr *at, const tc_sem *slot);
uint64_t ops_mut_mask(ops_lower *L, const tc_sem *callee, const tc_decl *d);
int    ops_field_part(ops_lower *L, const tc_sem *holder, const char *ctor, int ctorlen, const char *name, int len, int *ref);
int    ops_field_count(ops_lower *L, const tc_sem *t);
const char *ops_field_at(ops_lower *L, const tc_sem *t, int i, int *len, const tc_sem **type);
int    ops_rest_struct(ops_lower *L, int v, const tc_sem *t, const tc_expr *at, const char **skip, const int *skiplens, int nskip, int except);
int    ops_rest_array(ops_lower *L, int v, const tc_sem *elem, const tc_expr *at);

int    ops_call(ops_lower *L, tc_expr *e, int *open);
int    ops_new(ops_lower *L, tc_expr *e);
int    ops_spawn(ops_lower *L, tc_expr *e);
int    ops_method_call(ops_lower *L, const tc_expr *at, tc_method *m, const tc_sem *recv_type, int recv, int mark, const tc_sem *result);
const tc_decl *ops_fn_instance(ops_lower *L, const tc_decl *d, const tc_expr *e);
ops_target ops_fn_target(ops_lower *L, const tc_decl *d, const tc_expr *e);
int    ops_default(ops_lower *L, const tc_param *p, const tc_expr *at);
int    ops_operator(ops_lower *L, const tc_expr *e);
int    ops_union_bound(ops_lower *L, const tc_sem *named);
tc_sem *ops_bound(ops_lower *L, const tc_sem *named);
int    ops_operator_call(ops_lower *L, const tc_expr *e, int recv, int arg, int has_arg);

void   ops_stmt(ops_lower *L, tc_stmt *s);
int    ops_match(ops_lower *L, tc_expr *e, tc_stmt *s);
int    ops_select(ops_lower *L, tc_expr *e, tc_stmt *s);

#endif
