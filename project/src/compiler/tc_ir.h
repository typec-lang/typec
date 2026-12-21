/**
 * tc_ir.h - Typed, virtual-register intermediate representation.
 *
 * The bridge between the type-checked AST and `typev` bytecode v18. Modeled on the
 * reference IR: a typed, mostly-linear, virtual-register IR
 * with NO enforced SSA — straight-line mutable-register code with explicit `mov`, and
 * `label`/`jmp`/`br` defining the CFG implicitly over a flat instruction list.
 *
 * Every value-producing instruction carries an `tc_ir_type` so the backend's instruction
 * selector picks the right typev opcode variant (signed/unsigned/float/double/ptr).
 * The frontend's ~40 type kinds collapse here to scalars + pointer-kinds + void.
 *
 * Parallel-ready: each `tc_ir_func` is lowered independently from one declaration, so a
 * program's functions can be lowered concurrently on the thread pool (tc_pool). IR is
 * arena-owned (per-function during parallel lowering; promoted into the program after).
 */
#ifndef TC_IR_H
#define TC_IR_H

#include "tc_arena.h"

#include <stdint.h>
#include <stddef.h>

/* ---- IR type model ----------------------- */

/* Scalars fit one 64-bit register. Only four integer widths survive (64/8-bit,
 * each signed/unsigned): frontend int→I64, uint→U64, byte→U8. */
typedef enum {
    TC_IRS_I64, TC_IRS_U64, TC_IRS_I8, TC_IRS_U8,   /* integers (signedness kept for div/mod/shr/widen) */
    TC_IRS_F32, TC_IRS_F64,                          /* floats */
    TC_IRS_BOOL                                      /* esize 1; treated as u64 for arithmetic */
} tc_ir_scalar;

/* All pointer kinds are 8-byte GC/refcount handles; the kind drives GC bitmap
 * tracking and which alloc/access opcode family the backend uses. */
typedef enum {
    TC_IRP_STRUCT, TC_IRP_CLASS, TC_IRP_ARRAY, TC_IRP_CLOSURE, TC_IRP_COROUTINE,
    TC_IRP_STRING, TC_IRP_VARIANT, TC_IRP_INTERFACE, TC_IRP_FFI,
    TC_IRP_PROCESS, TC_IRP_CHANNEL, TC_IRP_SENDER, TC_IRP_RECEIVER
} tc_ir_ptr;

typedef enum { TC_IRT_SCALAR, TC_IRT_PTR, TC_IRT_VOID } tc_ir_type_tag;

typedef struct {
    tc_ir_type_tag tag;
    union { tc_ir_scalar scalar; tc_ir_ptr ptr; } u;
} tc_ir_type;

/* convenience constructors */
tc_ir_type tc_ir_scalar_t(tc_ir_scalar s);
tc_ir_type tc_ir_ptr_t(tc_ir_ptr p);
tc_ir_type tc_ir_void_t(void);

const char *tc_ir_op_name(int op);       /* dump name; "?" past the table (unit-locked) */
int  tc_ir_type_esize(tc_ir_type t);     /* VM element byte size (ptr=8, f32=4, i8/u8/bool=1, else 8) */
int  tc_ir_is_ptr(tc_ir_type t);
int  tc_ir_is_scalar(tc_ir_type t);
int  tc_ir_is_signed_int(tc_ir_type t);
int  tc_ir_is_float(tc_ir_type t);       /* f32 or f64 */
int  tc_ir_is_int(tc_ir_type t);         /* i64/u64/i8/u8 (not bool, not float) */
/* Registers 0..npredef-1 (params, then injected upvalues) are defined at frame ENTRY — by the
 * caller, by FS_CALL_CL's env injection, and again on every coroutine resume / TAILREC. The
 * validator, the register allocator and the constant evaluator all take that fact from here. */
struct tc_ir_func;
int  tc_ir_func_npredef(const struct tc_ir_func *f);

/* ---- virtual registers ------------------------------------------------- */
/* Unlike the reference (string names), typec uses dense integer ids per function —
 * the backend's live-interval allocator maps them to typev's 256 physical registers. */
typedef uint32_t tc_vreg;
#define TC_VREG_NONE ((tc_vreg)0xFFFFFFFFu)

/* ---- instruction set --------------------- */
/* Core slice first (constants/moves/arith/compare/control/call/ret); struct/array/
 * string/class/closure/coroutine families are added as lowering needs them. */
typedef enum {
    /* constants & moves */
    TC_IROP_CONST_INT, TC_IROP_CONST_FLOAT, TC_IROP_CONST_BOOL, TC_IROP_CONST_NULL,
    TC_IROP_MOV, TC_IROP_CLEAR_NULL,
    /* arithmetic & bitwise */
    TC_IROP_ADD, TC_IROP_SUB, TC_IROP_MUL, TC_IROP_DIV, TC_IROP_MOD, TC_IROP_NEG,
    TC_IROP_SHL, TC_IROP_SHR, TC_IROP_BAND, TC_IROP_BOR, TC_IROP_BXOR, TC_IROP_BNOT,
    TC_IROP_GLOBAL_GET, TC_IROP_GLOBAL_SET,   /* dest/a ↔ module-level const slot (imm = global index); nb bit0 = nullable scalar */
    /* comparison & logical */
    TC_IROP_CMP_LT, TC_IROP_CMP_LE, TC_IROP_CMP_GT, TC_IROP_CMP_GE, TC_IROP_CMP_EQ, TC_IROP_CMP_NE,
    TC_IROP_IS_NULL, TC_IROP_IS_TRUE, TC_IROP_IS_FALSE, TC_IROP_AND, TC_IROP_OR, TC_IROP_NOT,
    /* numeric conversion (widen/narrow keep int widths; cast crosses int/float/double) */
    TC_IROP_WIDEN, TC_IROP_NARROW, TC_IROP_CAST,
    /* control flow */
    TC_IROP_LABEL, TC_IROP_JMP, TC_IROP_BR, TC_IROP_RET, TC_IROP_EXIT,
    /* calls */
    TC_IROP_CALL, TC_IROP_CALL_METHOD, TC_IROP_CALL_CLOSURE,
    TC_IROP_FUNC_REF,       /* dest = function index of `name` (function value) */
    TC_IROP_CALL_INDIRECT,  /* a = funcidx reg; vals = args; dests = result (FS_CALL_R) */
    TC_IROP_FFI_CALL,       /* imm = ffi table index; vals = args; dests = result (FFI_CALL_D) */
    TC_IROP_CORO_ALLOC,     /* dest = coroutine over cfn `name` (CLOSURE_ALLOC + CORO_ALLOC_FROM), or over the cfn value in a */
    TC_IROP_YIELD,          /* single: a = value, nb bit0 = nullable-scalar yield (CORO_YIELD_NB, bit1 = value non-null → CLR);
                             * tuple: vals/nvals + arg_nb (top N regs). imm = 1 for `return` (CORO_RETURN: marks Completed).
                             * dests/ndests = the resume inputs, copied from the parameter slots after the resume */
    TC_IROP_CORO_RESUME,    /* a = coro reg; vals/nvals = resume args, each CORO_SET_ARG (arg_nb[i] = 1 ⇒ CORO_SET_ARG_NB:
                             * the register's null bit is copied VERBATIM, so it must be definite); then CORO_CALL;
                             * single: dest = result (nb ⇒ CORO_GET_RET_NB); tuple: dests/ndests + desttypes/dest_nb,
                             * result j read from top-offset N-1-j */
    TC_IROP_SPAWN,          /* dest = process over fn `name`; vals = args (PROC_SPAWN + PROC_SET_ARG) */
    TC_IROP_PROC_AWAIT,     /* a = process reg; dests[0]=result, dests[1]=status (PROC_RUN_AWAIT + PROC_GET_RET); imm 1 = tryAwait */
    TC_IROP_PROC_GET_ERR,   /* a = process reg; dests[0]=error code, dests[1]=error msg (PROC_GET_ERR) */
    TC_IROP_PROC_KILL,      /* a = process reg, b = signal/error code (PROC_KILL) */
    TC_IROP_IS_CLASS,       /* dest = (a is class uid=imm) ? 1 : 0 (OP_INTERFACE_IS_C_I + materialize) */
    TC_IROP_HAS_METHOD,     /* dest = (a's class carries the method NAMED by id imm) ? 1 : 0 (OP_I_HAS_M_I + materialize) */
    /* aggregates: string / array / struct / class */
    TC_IROP_STR_CONST, TC_IROP_STR_OP,   /* STR_OP: imm = unary sub-op (length, isEmpty, …) */
    TC_IROP_STR_CAT,                     /* a=lhs string, b=rhs, imm = rhs-type variant (0=S,1=I,2=U,3=F,4=D,5=PTR) */
    TC_IROP_STR_FROM_BYTES,              /* dest = string from byte[] a; imm = mode, 0 repair, 1 validate-or-null (VM STR_BALLOC) */
    TC_IROP_ISTC, TC_IROP_ISFC,          /* truthy-encoded &&/||: if a truthy/falsy → dest=a (RAW copy),
                                          * goto label_true; else goto label_false (eval RHS) */
    TC_IROP_ARRAY_ALLOC, TC_IROP_ARRAY_GET, TC_IROP_ARRAY_SET, TC_IROP_ARRAY_LENGTH, TC_IROP_ARRAY_SLICE,
    TC_IROP_ARRAY_PUSH, TC_IROP_ARRAY_POP,
    TC_IROP_ARRAY_RESIZE,   /* a = arr, b = new length (ARRAY_EXTEND_R; may grow → alloc) */
    TC_IROP_ARRAY_RESIZE_V, /* a = arr, b = new length, c = prototype value (ARRAY_EXTEND_V: new slots filled) */
    TC_IROP_PROC_PID,       /* dest = pid of process a (PROC_PID, v20) */
    TC_IROP_TAILREC,        /* frame-reusing SELF tail call: vals = args (+arg_nb), name = self (TAILREC, v20) */
    TC_IROP_ARRAY_INSERT,   /* a = arr, b = idx, c = val (ARRAY_INSERT; may grow → alloc) */
    TC_IROP_ARRAY_REMOVE,   /* dest = removed val; a = arr, b = idx (ARRAY_REMOVE) */
    TC_IROP_ARRAY_CONCAT,   /* dest = new arr; a = lhs arr, b = rhs arr (ARRAY_CONCAT; allocates) */
    TC_IROP_ARRAY_COPYFROM, /* a = dst arr, b = src arr, c = start idx (ARRAY_EXTEND_FROM; in-place blit) */
    TC_IROP_ARRAY_INDEX_OF, /* dest = index-or-max-uint; a = arr, b = needle (ARRAY_INDEX_OF) */
    TC_IROP_ARRAY_CONTAINS, /* dest = bool; a = arr, b = needle (ARRAY_CONTAINS) */
    TC_IROP_THROW,          /* a = error-message string reg; imm = exit code, 0 for a `throw` (no return) */
    TC_IROP_CORO_STATE,     /* dest = state (0..3 as u64); a = coroutine (CORO_STATE) */
    TC_IROP_STRUCT_ALLOC, TC_IROP_STRUCT_GET, TC_IROP_STRUCT_SET,
    TC_IROP_CLASS_ALLOC, TC_IROP_CLASS_GET, TC_IROP_CLASS_SET,
    TC_IROP_ARENA_BEGIN, TC_IROP_ARENA_END, /* scoped GC switch; END replaces a result with a message envelope */
    TC_IROP_CHAN_NEW,       /* dest = channel; a = capacity reg (CHAN_NEW) */
    TC_IROP_CHAN_SEND,      /* a = channel, b = value; dest = status (CHAN_SEND).
                             * imm bit0   = trySend (non-blocking CHAN_TRY_SEND);
                             * imm bits1-3 = CHAN_CH_PREFIX mode + 1 (0 = no prefix, 1 = mode 0
                             *   channel handle, 2 = mode 1 heap reference, 3 = mode 2 nullable
                             *   basic, 4 = mode 3 closure) — see tc_emit.h.
                             * Packed into imm rather than nb: nb means BNT null bits and the IR
                             * validator enforces that meaning. */
    TC_IROP_CHAN_RECV,      /* a = channel; dests[0]=value, dests[1]=status (CHAN_RECV) */
    TC_IROP_CHAN_CLOSE,     /* a = channel (CHAN_CLOSE) */
    TC_IROP_SELECT_BEGIN,   /* dest = select handle; imm = num non-default cases (SELECT_BEGIN) */
    TC_IROP_SELECT_ADD_SEND,/* a = handle, b = channel, c = value (SELECT_ADD_SEND) */
    TC_IROP_SELECT_ADD_RECV,/* a = handle, b = channel; dest = value dst (SELECT_ADD_RECV) */
    TC_IROP_SELECT_WAIT,    /* dest = winner index; imm = has_default flag (SELECT_WAIT) */
    TC_IROP_PROC_SELF,      /* dest = pid of the CURRENT process (PROC_SELF) */
    TC_IROP_PROC_YIELD,     /* cooperative yield of the current process (PROC_YIELD); no operands */
    TC_IROP_SHARED_SPAWN,   /* dest = the owner's process handle; a = the mailbox's receiver, b = the thunk;
                             * imm = 1 when the value is a pointer (SHARED_SPAWN) */
    TC_IROP_CLOSE_ON_DROP,  /* a = object, b = channel: the channel closes when the object is collected (CLOSE_ON_DROP) */
    TC_IROP_PROC_NOTIFY,    /* a = target proc, b = exit channel; dest = status (PROC_NOTIFY) */
    TC_IROP_ASK_TOKEN,      /* dest = a reply token for this process (ASK_TOKEN) */
    TC_IROP_ASK_REPLY,      /* a = token, b = value; imm = how it crosses: 0 scalar, 1 nullable scalar, 2 object, 3 channel */
    TC_IROP_ASK_WAIT,       /* a = token, b = the post's status; dest = the replied value (ASK_WAIT) */
    /* Family B -- a counted range loop as the VM's FORI/FORL pair. a = idx, b = limit, c = step: three vregs the
     * allocator places as a CONTIGUOUS TRIPLE (idx, idx+1, idx+2) when it can; the emitter checks and otherwise
     * expands to the classic words, so correctness never depends on placement. Signedness -- FORII/FORLI vs
     * FORIU/FORLU -- comes from `type`, the loop variable's own (never one form for all). */
    TC_IROP_FOR_PREP,       /* entry test: if !(idx < limit) goto label_false (the loop end); falls through to the body */
    TC_IROP_FOR_LOOP,       /* back-edge: idx += step; if (idx < limit) goto label_true (the body); falls through to the end.
                             * dest = a = idx: it WRITES the induction variable, and every def-use pass must see that def */
    TC_IROP_PTR_EQ,         /* dest = 1 when opaque<ptr> wrappers a and b are both null or hold the same native pointer (UOBJ_EQ) */
    TC_IROP_KIND_COUNT
} tc_ir_op;

typedef struct tc_spawn_site {
    struct tc_spawn_site *next;
    const char *file, *note;
    unsigned line, col;
} tc_spawn_site;

/* One instruction. `dest` is TC_VREG_NONE for value-less ops; multi-value ops
 * (call/ret) use the `vals`/`dests` arrays. `type` is the operation's IR type,
 * carried for backend instruction selection. */
typedef struct tc_ir_instr {
    tc_ir_op    op;
    tc_ir_type  type;
    tc_vreg     dest;
    tc_vreg     a, b, c;              /* primary operands (lhs/rhs, src, condition; c = array_set value) */
    unsigned    line;
    int64_t     imm;                  /* const_int value / label id / typeId / signedness flag */
    union { double fimm; tc_spawn_site *spawn_site; };
    /* multi-operand ops (calls, ret): operand registers + their types */
    const char *file;
    tc_vreg    *vals;
    tc_ir_type *valtypes;
    tc_vreg    *dests;  int ndests, nvals;
    tc_ir_type *desttypes;            /* per-DEST types; NULL ⇒ every dest has `type`. Needed because
                                       * a multi-dest op can be MIXED: PROC_GET_ERR yields (uint code,
                                       * string msg), CHAN_RECV (value, uint status), a tuple call any
                                       * combination. The GC map keys "is this register a pointer?" off
                                       * the def's type, so one type for all dests silently left the
                                       * STRING half unmarked — and GC then freed a live error message. */
    int         label_true, label_false;   /* br targets (label ids); jmp/label use `imm` */
    const char *name;   int namelen;       /* call target (mangled), label name, etc. */
    const char *ffi_method; int ffi_methodlen;   /* FFI_CALL: the method name for the loader's name-match; `name` holds the library */
    const struct tc_ir_instr **shapes; int nshapes;   /* FFI_CALL: STRUCT_ALLOC records of the structs native code can build */
    int         cast_kind;                 /* TC_IROP_CAST: which numeric conversion */
    tc_ir_type *field_types;               /* STRUCT_ALLOC/CLASS_ALLOC: ordered field IR types (count = imm); NULL ⇒ all-scalar-i64 */
    signed char *arg_nb;                   /* CALL / TAILREC / tuple RET & YIELD: per-arg null-bit handling (0=plain, 1=MOV_RR_N, 2=MOV+CLR_NULL);
                                            * CORO_RESUME: 1 = deliver with CORO_SET_ARG_NB (the register's bit is definite), 0 = plain */
    signed char *dest_nb;                  /* CALL with a tuple result: per-DEST null-bit handling,
                                          * same encoding as arg_nb. Copying results out of the
                                          * return window is a plain MOV without this, which drops
                                          * the null bit of every nullable scalar in the tuple. */
    signed char *arg_chan;                 /* SPAWN: per-arg transfer kind (0 plain, 1 channel ⇒ _CHAN, 2 GC ptr ⇒ _PTR, 3 nullable scalar ⇒ _NB); NULL ⇒ none */
    unsigned    may_write : 1;             /* FFI_CALL: the foreign function has a `mut` parameter */
    unsigned    nb : 2;                    /* field/array get/set: bit0=slot nullable, bit1=src nullable. ret: bit0=nullable */
    signed char *field_null;               /* STRUCT_ALLOC/CLASS_ALLOC: per-field nullable-basic flag (FIELD_FLAG_NULLABLE); NULL ⇒ none */
} tc_ir_instr;

/* ---- functions & program ---------------------------------------------- */

typedef struct { const char *name; int namelen; tc_ir_type type; } tc_ir_param;

typedef struct tc_ir_func {
    const char  *name; int namelen;        /* mangled global name */
    const char  *file;
    unsigned     line, current_line;
    int          leaf_stop, summary_stop;
    tc_ir_param *params; int nparams;      /* lifted lambdas append nupvals typed entries past nparams (upvalue types) */
    tc_ir_type  *rettypes; int nrettypes;  /* tuple returns flattened to N entries */
    tc_ir_instr *code; int ncode, codecap;
    tc_vreg      nregs;                    /* next free vreg id (monotonic per function) */
    int          nlabels;                  /* next free label id */
    int          nupvals;                  /* # upvalue registers (vregs nparams..nparams+nupvals-1), injected by FS_CALL_CL */
    unsigned     is_closure : 1;
    unsigned     is_arena_body : 1;
    unsigned     is_coroutine : 1;
    unsigned     is_entry : 1;             /* the entry file's top-level `main`: runs the global prologue */
    unsigned     is_ask_body : 1;          /* a `when` expression body: its last upvalue is the reply token (TV_FUNC_ASK_BODY) */
    unsigned     has_bnt : 1;              /* emits BNT null-register ops → VM must allocate reg null-bits */
    unsigned     ret_snull : 1;            /* return type is a nullable scalar → FS_RET_N carries the null bit */
    int          errors;                   /* codegen hard errors (unlowerable constructs); per-function so
                                              parallel lowering stays race-free — summed serially after */
    tc_arena    *arena;                    /* owning arena (per-thread during parallel lowering) */
} tc_ir_func;

/* a module-level `let const` slot (global reads silently produced 0) */
typedef struct {
    const char *name; int namelen; tc_ir_type type; struct tc_expr *init;
    const void *decl;   /* identity: the tc_vardecl (module / namespace `let`) or tc_attr (static attribute) this slot holds —
                         * two files may both declare `local let const K`, so slots resolve by declaration, never by name */
    const void *dsource; /* a destructured name: the declaration that initializes it and its siblings */
    uint64_t    order;  /* initialization rank from the read graph: slots are laid out pointer-first for
                         * the GC, so the prologue initializes them in THIS order, not slot order */
    const char *src;    /* the declaring file (interned path): its initializer resolves names as that file sees them */
    struct tc_decl *ns; /* the namespace the declaration sits in (a namespace let, a namespaced class's static), or NULL */
    int snull;          /* a nullable scalar: the next slot holds 1 when the value is present */
    const void *annotation;                /* the declared tc_type, NULL when the initializer gives the type */
} tc_ir_global;

/* one FFI table entry: a native function in library `lib`, at method `ordinal`, with the given arity */
typedef struct { const char *lib; int liblen; const char *method; int methodlen; int ordinal; int nargs; int nrets; } tc_ffi_entry;

/* one method table entry beyond a class's own function names: the class answers to `ikey` with its `ckey` function */
typedef struct { const char *cls; int clslen; const char *ikey; int ikeylen; const char *ckey; int ckeylen;
                 int exact;                  /* `cls` is one instance's name; else a declaration's, and its instances are `cls$…` */
} tc_ir_malias;

typedef struct tc_ir_program {
    int no_spawn_proofs;
    tc_spawn_site **spawn_notes;
    tc_ir_global *globals; int nglobals;   /* ptr-typed slots FIRST (VM GC roots globals by prefix) */
    tc_ir_func **funcs; int nfuncs, funccap;
    tc_arena    *arena;
    /* whole-program method coloring: slot i ↔ mnames[i] (for interface virtual dispatch) */
    const char **mnames; int *mnamelens; int nmnames;   /* interned method names (the name UNIVERSE) */
    int *mslots;                                       /* name index -> colored slot; -1 = no class carries it */
    int num_method_slots;                              /* chromatic number, i.e. the vtable width */
    /* method NAMES some class / interface / impl / prototype declares more than once (whole-program):
     * their dispatch names carry the parameter signature (`[]@s`, `[]@i`) — see tc_codegen.c
     * method_key. Everything else dispatches under the bare name. */
    const char **ovl_names; int *ovl_lens; int novl;
    /* Method table entries beyond a class's own function names: another name of a method
     * (`fn get | at`), and the bound dispatch key of an overloaded method where it differs from the
     * function's own key (`C<string>.get(x: T)` is the function `get@T` and answers to `get@string`).
     * The class shape carries both keys and its table maps slot(ikey) to the `ckey` function (tc_tvbc). */
    tc_ir_malias *maliases; int nmaliases;
    /* variant CONSTRUCTOR identities, program-wide: key i is `Name(p1,p2)` (the constructor's name and
     * its payload names), and i is the tag a value of that constructor carries, whichever variant
     * declared it (spec 3.3.3: identity by name and payload shape, not by position) */
    const char **ctor_keys; int *ctor_keylens; int nctor_keys;
    /* FFI table (register-direct FFI): FFI_CALL_D's `d` operand indexes this */
    tc_ffi_entry *ffi; int nffi, ffi_cap;
    /* emitter: per function, 1 = changes the shape of nothing that existed before its call, 2 = may */
    signed char *quiet_memo; int quiet_memo_n;
    unsigned char *taken_memo; int taken_memo_n;   /* emitter: per function, 1 = a function value of it is made somewhere */
    void *effect_memo; int effect_memo_n;       /* emitter: per function, what it may write (see tc_emit.c) */
    /* class-name → stable uid registry (interned; uid = index) for shape uids + `as?` */
    const char **cnames; int *cnamelens; int nclass_uids, class_uid_cap;
    /* per-job arenas from parallel lowering — hold the function IR; freed by tc_ir_program_release */
    tc_arena *warenas; int nwarenas;
} tc_ir_program;

/* free the per-job lowering arenas (call after the program has been fully consumed / emitted) */
void tc_ir_program_release(tc_ir_program *p);

/* intern an FFI table entry (dedup by lib+ordinal); returns its table index */
int tc_ir_ffi_intern(tc_ir_program *p, const char *lib, int liblen, const char *method, int methodlen, int ordinal, int nargs, int nrets);

/* stable per-class uid keyed by class name (for CLASS_ALLOC shape uid + `as?` OP_INTERFACE_IS_C_I) */
int tc_ir_class_uid(tc_ir_program *p, const char *name, int len);

/* global method slot (color) for a method name; -1 if not colored */
int tc_ir_method_slot(const tc_ir_program *p, const char *name, int len);
int tc_ir_method_overloaded(const tc_ir_program *p, const char *name, int len);   /* declared ≥2× in one type somewhere */
/* Method NAME id: the name's index in the interned universe — unique per name, unlike the colored
 * slot, which two names that never share a class may reuse. OP_I_HAS_M_I and the class method-name
 * bitmap speak this id (a color-keyed bitmap answered "has draw" for a class carrying `area` on the
 * same color). -1 when the name is not in the universe. */
int tc_ir_method_name_id(const tc_ir_program *p, const char *name, int len);

/* Does this op's dest have to stay ROOTED past its last read, to the end of the function?
 *
 * `spawn` returns a tv_proc_wrapper allocated in the PARENT's GC heap, and the child writes its
 * result THROUGH that pointer when it completes (tv_deliver_result). typev roots wrappers only
 * from the parent's registers — tvgc_vm_scan_roots covers globals, the export table, the remembered
 * set and the GC-mapped register file, and a live child's wrapper is in none of the first three.
 * So the register PROC_START wrote it into IS the only root, and normal last-use liveness frees
 * it the instant the handle stops being read (`let p = spawn f()` where `p` is never awaited).
 * The cell is then handed to the next allocation and the dying child corrupts whatever took its
 * place. Both tc_regalloc.c and tc_tvbc.c's GC map honour this. */
int tc_ir_op_pins_dest_to_end(tc_ir_op op);
/* The type of the VALUE an instruction writes to `dest`. Almost always `in->type`, but ARRAY_ALLOC
 * stamps its ELEMENT type there (it drives the shape byte) while its dest is the array itself —
 * anything deciding pointer-ness of a register (the GC map, closure-env pushes) must ask this. */
tc_ir_type tc_ir_dest_type(const tc_ir_instr *in);

/* ---- builders ---------------------------------------------------------- */

tc_ir_func *tc_ir_func_new(tc_arena *a, const char *name, int namelen);
tc_vreg     tc_ir_new_reg(tc_ir_func *f);          /* fresh virtual register */
int         tc_ir_new_label(tc_ir_func *f);        /* fresh label id */
tc_ir_instr *tc_ir_emit(tc_ir_func *f, tc_ir_op op);  /* append a zeroed instr (fill fields on the returned ptr) */

void        tc_ir_program_init(tc_ir_program *p, tc_arena *a);
void        tc_ir_program_add(tc_ir_program *p, tc_ir_func *f);

/* Textual "LIR" dump (debugging), to a FILE-less buffer-growing sink via fputs-style. */
void        tc_ir_func_dump(const tc_ir_func *f, void *fp /* FILE* */);
void        tc_ir_program_dump(const tc_ir_program *p, void *fp);

#endif /* TC_IR_H */
