#ifndef TC_OPS_H
#define TC_OPS_H

#include <stdint.h>
#include <stdio.h>

#include "tc_check.h"

#define TC_OPS_NONE (-1)

typedef enum tc_op_kind {
    TC_OP_NEW,        /* res part=tc_ops_new ref=name args=parts */
    TC_OP_COPY,       /* res a */
    TC_OP_READ,       /* res a part=tc_ops_part ref */
    TC_OP_WRITE,      /* a */
    TC_OP_STORE,      /* a b=value part=tc_ops_part ref flags=TC_OPF_CONST when the part takes a const value */
    TC_OP_CALL,       /* res b=results a=receiver part=tc_ops_target ref args */
    TC_OP_MAKEFN,     /* res part=tc_ops_target ref args=captures */
    TC_OP_RUN,        /* res b=results a=function args ref=mut parameters: an index into the body's masks */
    TC_OP_SPAWN,      /* res a=receiver or function part=tc_ops_target ref args */
    TC_OP_AWAIT,      /* res b=results a=handle */
    TC_OP_AWAITALL,   /* res b=results a=handles */
    TC_OP_MAKECORO,   /* res a=function */
    TC_OP_RESUME,     /* res b=results a=instance args ref=mut parameters: an index into the body's masks */
    TC_OP_PUBLISH,    /* a ref=global */
    TC_OP_SEND,       /* a=channel b=value */
    TC_OP_OWNER,      /* res a=receiver or function part=tc_ops_target ref args */
    TC_OP_ASK,        /* res a=handle b=function */
    TC_OP_POST,       /* a=handle b=function */
    TC_OP_GET,        /* res a=slot */
    TC_OP_SET,        /* a=slot b=value */
    TC_OP_GLOBAL,     /* res ref=global */
    TC_OP_YIELD,      /* res b=results a or args */
    TC_OP_BRANCH,     /* a=next else or end b=end */
    TC_OP_ELSE,       /* a=next else or end */
    TC_OP_LOOP,       /* a=step or end b=end */
    TC_OP_STEP,
    TC_OP_DO,         /* b=end */
    TC_OP_END,
    TC_OP_BREAK,      /* a=loop */
    TC_OP_BREAKIF,    /* a=loop */
    TC_OP_CONTINUE,   /* a=loop */
    TC_OP_LEAVE,      /* a=do */
    TC_OP_RETURN,     /* a or args */
    TC_OP_FAIL,       /* a */
    TC_OP__COUNT
} tc_op_kind;

typedef enum tc_ops_new {
    TC_NEW_STRUCT, TC_NEW_CLASS, TC_NEW_ARRAY, TC_NEW_VARIANT, TC_NEW_HANDLE, TC_NEW_COPY
} tc_ops_new;

typedef enum tc_ops_part {
    TC_PART_FIELD,     /* ref=name */
    TC_PART_ELEMENT,
    TC_PART_UNWRAPPED,
    TC_PART_PAYLOAD,   /* ref=position */
    TC_PART_FIELDS
} tc_ops_part;

typedef enum tc_ops_target {
    TC_TARGET_BODY,       /* ref=body */
    TC_TARGET_DECLARED,   /* ref=contract */
    TC_TARGET_OPERATOR,   /* ref=name */
    TC_TARGET_UNKNOWN,    /* ref=name */
    TC_TARGET_VALUE       /* a=function */
} tc_ops_target;

enum {
    TC_OPF_CONST    = 1 << 0,
    TC_OPF_TRY      = 1 << 1,
    TC_OPF_OWNER    = 1 << 2,
    TC_OPF_DETACHED = 1 << 3,
    TC_OPF_GENERIC  = 1 << 4,
    TC_OPF_ATTR     = 1 << 5,
    TC_OPF_COPIED   = 1 << 6,
    TC_OPF_ITEM     = 1 << 7,
    TC_OPF_PUSH     = 1 << 8,
    TC_OPF_PUBLISH  = 1 << 10,
    TC_OPF_OBJECT   = 1 << 9    /* STORE: the part holds an object or none, not a number, a bool or an enum */
};

typedef enum tc_ops_type_kind {
    TC_TYPE_OTHER, TC_TYPE_CLASS, TC_TYPE_STRUCT, TC_TYPE_ARRAY, TC_TYPE_VARIANT, TC_TYPE_FUNCTION, TC_TYPE_HANDLE,
    TC_TYPE_INTERFACE, TC_TYPE_OPEN
} tc_ops_type_kind;

enum {
    TC_TYPEF_FN   = 1 << 0,
    TC_TYPEF_RUN  = 1 << 1,
    TC_TYPEF_MADE = 1 << 2
};

typedef struct tc_ops_type {
    const tc_sem *sem;
    const void *decl;
    uint8_t kind, flags;
    uint16_t nparams;
    uint32_t parts, nparts;
    uint32_t fits, nfits;
} tc_ops_type;

typedef struct tc_op {
    uint8_t  kind, part;
    uint16_t flags;
    uint32_t line, col;
    int32_t  res, a, b;
    uint32_t ref, args;
} tc_op;

typedef enum tc_ops_slot_kind {
    TC_SLOT_LOCAL, TC_SLOT_PARAM, TC_SLOT_RECEIVER, TC_SLOT_CAPTURE, TC_SLOT_SELF, TC_SLOT_TEMP
} tc_ops_slot_kind;

enum {
    TC_SLOTF_CONST      = 1 << 0,
    TC_SLOTF_CONST_TYPE = 1 << 1,
    TC_SLOTF_MUT        = 1 << 2,
    TC_SLOTF_PLAIN      = 1 << 3,
    TC_SLOTF_NO_WRITE   = 1 << 4
};

typedef struct tc_ops_slot {
    const char *name; int namelen;
    uint8_t kind, flags;
    int32_t outer;
    uint32_t line;
    int32_t type;
} tc_ops_slot;

typedef struct tc_ops_name { const char *s; int len; } tc_ops_name;

typedef enum tc_ops_body_kind {
    TC_BODY_FN, TC_BODY_METHOD, TC_BODY_PROTOTYPE, TC_BODY_LAMBDA, TC_BODY_NESTED,
    TC_BODY_GLOBAL, TC_BODY_ATTR, TC_BODY_STATIC_ATTR, TC_BODY_STATIC_BLOCK, TC_BODY_DEFAULT
} tc_ops_body_kind;

enum {
    TC_BODYF_CORO     = 1 << 0,
    TC_BODYF_PURE     = 1 << 1,
    TC_BODYF_STATIC   = 1 << 2,
    TC_BODYF_GENERIC  = 1 << 3,
    TC_BODYF_INSTANCE = 1 << 4,
    TC_BODYF_WHEN     = 1 << 5,
    TC_BODYF_BUILDER  = 1 << 6,
    TC_BODYF_DONE     = 1 << 7,
    TC_BODYF_ANSWERS  = 1 << 8
};

typedef struct tc_ops_body {
    uint8_t kind;
    uint16_t flags;
    int parent, rank;
    const char *name; int namelen;
    const char *mname; int mnamelen;
    const char *path, *src; uint32_t line, col;
    int origin;
    uint32_t rconst;
    const tc_decl *decl, *owner, *impl;
    const tc_type *binding;
    const tc_method *method;
    const tc_expr *expr;
    const tc_stmt *block;
    const tc_vardecl *var;
    const tc_attr *attr;
    const tc_param *params; int nparams;
    tc_sem **targs; int ntargs;
    tc_op *ops; int nops;
    int32_t *pool; int npool;
    tc_ops_slot *slots; int nslots, receiver, ncaptures;
    tc_ops_name *names; int nnames;
    int nvalues;
    int32_t *types;
    uint64_t *masks; int nmasks;
} tc_ops_body;

typedef enum tc_ops_contract_kind { TC_CONTRACT_INTERFACE, TC_CONTRACT_METHOD, TC_CONTRACT_EXTERN, TC_CONTRACT_FN } tc_ops_contract_kind;

enum {
    TC_CONTRACTF_PURE     = 1 << 0,
    TC_CONTRACTF_STATIC   = 1 << 1,
    TC_CONTRACTF_RECEIVER = 1 << 2
};

typedef struct tc_ops_contract {
    uint8_t kind, flags;
    const tc_decl *owner;
    const tc_method *method;
    const tc_decl *fn;
    const char *name; int namelen;
    int nparams;
    uint64_t mut;
    const tc_sem *iface;
    const tc_sem *signature;
    int32_t *fits; int nfits;
} tc_ops_contract;

typedef struct tc_ops_global {
    const char *name; int namelen;
    const tc_decl *owner;
    const tc_vardecl *var;
    const tc_attr *attr;
    int body;
    int fns, nfns;
    uint8_t open;
} tc_ops_global;

typedef struct tc_ops_global_fn { int global; const char *field; int fieldlen; int body; } tc_ops_global_fn;

typedef struct tc_ops {
    tc_arena arena;
    tc_ops_body *bodies; int nbodies, capbodies;
    tc_ops_contract *contracts; int ncontracts, capcontracts;
    tc_ops_global *globals; int nglobals, capglobals;
    tc_ops_global_fn *gfns; int ngfns, capgfns;
    tc_ops_type *types; int ntypes, captypes;
    int32_t *tpool; int ntpool, captpool;
    uint8_t *tfixed;
    int32_t *tindex;
    long nops;
    int unhandled;
    long generic_uses[TC_BODY_DEFAULT + 1];
} tc_ops;

/* tc_ops_lower takes a module whose check raised no error outside tc_ops_rule_judged (the rules the
 * analysis of permissions and sharing itself decides), and no parse or load error: every node then
 * carries the checker's stamps. It returns NULL for any other module. The result points into the
 * syntax tree and into the checker's memory: free it with tc_ops_free before either is released. */
int     tc_ops_rule_judged(tc_rule rule);
int     tc_ops_can_lower(const tc_check *cc, const tc_module *m);
tc_ops *tc_ops_lower(tc_check *cc, tc_module *m, FILE *report);
void    tc_ops_free(tc_ops *p);

uint64_t tc_ops_mut_bit(int param);
int     tc_ops_type_of(const tc_ops_body *b, int value);
int     tc_ops_verify(const tc_ops *p, FILE *out);

void    tc_ops_print_body(const tc_ops *p, int body, FILE *out);
void    tc_ops_print(const tc_ops *p, const char *skip_prefix, FILE *out);
void    tc_ops_print_types(const tc_ops *p, const char *skip_prefix, FILE *out);

#endif
