
#ifndef TYPEV_H
#define TYPEV_H

#include <errno.h>
#include "tv_compat.h"
#include "tvbc.h"
#include "tvgc.h"
#include "tvloader.h"
#include "tcffi/tvffi.h"
#include "tv_io_platform.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <assert.h>

struct tv_scheduler;
struct tv_worker;
struct tv_process;
struct tv_runtime;

struct tv_core;
void tv_set_null_deref_error(struct tv_core* core, const uint32_t* pc);
void tv_set_index_oob_error(struct tv_core* core, const uint32_t* pc, uint64_t idx, uint64_t len);

typedef union tv_reg {
    int8_t i8;
    int16_t i16;
    int32_t i32;
    int64_t i64;
    uint8_t u8;
    uint16_t u16;
    uint32_t u32;
    uint64_t u64;
    float f32;
    double f64;
    uintptr_t ptr;
} tv_reg;


typedef enum tv_obj_type {
    TV_OBJ_STRUCT = 0,
    TV_OBJ_STRUCT_PTR,
    TV_OBJ_ARRAY,
    TV_OBJ_ARRAY_PTR,
    TV_OBJ_CLASS,
    TV_OBJ_CLASS_PTR,
    TV_OBJ_STRING,
    TV_OBJ_CLOSURE,
    TV_OBJ_UOBJ,
    TV_OBJ_COROUTINE,
    TV_OBJ_PROC_HANDLE,
    TV_OBJ_IMAGE,       /* a closure image (vm_asm.c): never in a heap; the type lets a send tell it from a closure */
} tv_obj_type;


typedef struct tv_struct {
    tv_obj_header header;
    uint64_t* data;
    uint8_t   ptrbm[32];
    uint16_t  shape_id;
    uint8_t   nfields;
    uint8_t   _pad;
} tv_struct;

typedef struct tv_string {
    tv_obj_header header;
    uint64_t len;
    uint64_t char_count;
    uint8_t* data;
    uint32_t hash;
    uint32_t _ipad;
} tv_string;

#include "tv_sbuf.h"

typedef struct tv_class {
    tv_obj_header header;
    uint32_t*  gmethods;
    uint64_t*  method_name_bm;
    uint16_t*  foffset;
    uint64_t*  ptrbm;
    uint32_t   uid;
    uint16_t   nmethods;
    uint16_t   method_name_bm_size;
    uint8_t    nfields;
    uint8_t*   data;
} tv_class;

typedef struct tv_array {
    tv_obj_header header;
    uint64_t len;
    uint64_t cap;
    uint8_t  isptr;
    uint8_t  esize;
    uint8_t  ext_flags;
    uint8_t  _pad_ext;         /* share guard: a frozen array's spare room is kept in the two bufring fields */
    uint16_t bufring_buf_id;
    uint16_t bufring_worker;   /* whose ring lent the buffer; set with the id at delivery */
    uint8_t* data;
    uint8_t* nullbm;
} tv_array;

#define TV_ARRAY_EXT_BUFRING  0x01
#define TV_ARRAY_EXT_NULLABLE 0x02
/* Transferred packets do not feed the receiver-only array allocation cache. */
#define TV_ARRAY_EXT_PACKET   0x04

static inline uint64_t tv_array_real_cap(const tv_array* a) {
    if (!a->header._shared || a->_pad_ext != 1 || (a->ext_flags & (TV_ARRAY_EXT_BUFRING | TV_ARRAY_EXT_PACKET))) return a->cap;
    return a->cap + ((uint64_t)a->bufring_buf_id | ((uint64_t)a->bufring_worker << 16));
}

#if defined(__GNUC__) || defined(__clang__)
#define TV_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define TV_UNLIKELY(x) (x)
#endif

static inline int tv_array_data_is_embedded(const tv_array* arr) {
    return arr->data == (const uint8_t*)(arr + 1);
}

static inline int tv_array_is_ptr_array(const tv_array* arr) {
    return arr && (tvgc_hdr_load(arr) & TVGC_TYPE_MASK) == TV_OBJ_ARRAY_PTR
               && arr->esize == sizeof(uintptr_t);
}

#define TV_ARR_NB_BYTES(n)     (((n) + 7) / 8)
#define TV_ARR_NB_GET(arr, i)  ((arr)->nullbm[(i) / 8] &  (1 << ((i) % 8)))
#define TV_ARR_NB_SET(arr, i)  ((arr)->nullbm[(i) / 8] |= (1 << ((i) % 8)))
#define TV_ARR_NB_CLR(arr, i)  ((arr)->nullbm[(i) / 8] &= ~(1 << ((i) % 8)))

static inline void tv_array_embed_nullbm(tv_array* arr, size_t data_size) {
    arr->nullbm = (uint8_t*)(arr + 1) + data_size;
}

static inline void tv_arr_nb_shift_right(uint8_t* bm, uint64_t from, uint64_t count) {
    for (uint64_t i = count; i > from; i--) {
        uint64_t src = i - 1;
        if (bm[src / 8] & (1 << (src % 8)))
            bm[i / 8] |= (1 << (i % 8));
        else
            bm[i / 8] &= ~(1 << (i % 8));
    }
}

static inline void tv_arr_nb_shift_left(uint8_t* bm, uint64_t from, uint64_t count) {
    for (uint64_t i = from; i + 1 < count; i++) {
        uint64_t src = i + 1;
        if (bm[src / 8] & (1 << (src % 8)))
            bm[i / 8] |= (1 << (i % 8));
        else
            bm[i / 8] &= ~(1 << (i % 8));
    }
    if (count > 0)
        bm[(count - 1) / 8] &= ~(1 << ((count - 1) % 8));
}

static inline void tv_arr_nb_copy(uint8_t* dst, const uint8_t* src, uint64_t count) {
    if (count == 0) return;
    size_t bytes = TV_ARR_NB_BYTES(count);
    memcpy(dst, src, bytes);
    uint8_t rem = count % 8;
    if (rem > 0)
        dst[bytes - 1] &= (uint8_t)((1 << rem) - 1);
}

static inline void tv_arr_nb_set_range(uint8_t* bm, uint64_t from, uint64_t to) {
    if (from >= to) return;
    uint64_t first_byte = from / 8, last_byte = (to - 1) / 8;
    uint8_t head_mask = (uint8_t)(0xFFu << (from % 8));
    uint8_t tail_mask = (uint8_t)(0xFFu >> (7 - ((to - 1) % 8)));
    if (first_byte == last_byte) {
        bm[first_byte] |= (uint8_t)(head_mask & tail_mask);
        return;
    }
    bm[first_byte] |= head_mask;
    if (last_byte > first_byte + 1)
        memset(bm + first_byte + 1, 0xFF, last_byte - first_byte - 1);
    bm[last_byte] |= tail_mask;
}

static inline void tv_arr_nb_copy_range(uint8_t* dst, uint64_t dst_start,
                                         const uint8_t* src, uint64_t src_start,
                                         uint64_t count) {
    if (count == 0) return;

    if ((src_start & 7) == (dst_start & 7)) {
        uint64_t produced = 0;

        while ((((dst_start + produced) & 7) != 0) && produced < count) {
            uint64_t si = src_start + produced;
            uint64_t di = dst_start + produced;
            uint8_t  bit = (uint8_t)(1u << (di & 7));
            if ((src[si >> 3] >> (si & 7)) & 1) dst[di >> 3] |= bit;
            else                                dst[di >> 3] &= (uint8_t)~bit;
            produced++;
        }

        uint64_t remaining  = count - produced;
        uint64_t full_bytes = remaining >> 3;
        if (full_bytes) {
            uint64_t dbyte = (dst_start + produced) >> 3;
            uint64_t sbyte = (src_start + produced) >> 3;
            memcpy(dst + dbyte, src + sbyte, full_bytes);
            produced += full_bytes * 8;
        }

        while (produced < count) {
            uint64_t si = src_start + produced;
            uint64_t di = dst_start + produced;
            uint8_t  bit = (uint8_t)(1u << (di & 7));
            if ((src[si >> 3] >> (si & 7)) & 1) dst[di >> 3] |= bit;
            else                                dst[di >> 3] &= (uint8_t)~bit;
            produced++;
        }
        return;
    }

    for (uint64_t i = 0; i < count; i++) {
        uint64_t si = src_start + i;
        uint64_t di = dst_start + i;
        uint8_t  bit = (uint8_t)(1u << (di & 7));
        if ((src[si >> 3] >> (si & 7)) & 1) dst[di >> 3] |= bit;
        else                                dst[di >> 3] &= (uint8_t)~bit;
    }
}

typedef struct tv_closure {
    tv_obj_header header;
    tv_reg*    ups;
    uint8_t*   ptrf;
    uintptr_t* faddr;
    uint16_t   func_index;
    uint8_t    envsize;
    uint8_t    envcounter;
    uint8_t    offset;
    uint8_t*   upbm;

} tv_closure;

#define TV_CLOSURE_UPVAL_IS_PTR(ptrf, i) (((ptrf)[(i) / 8u] >> ((i) % 8u)) & 1u)
#define TV_CLOSURE_UPVAL_SET_PTR(ptrf, i) \
    ((ptrf)[(i) / 8u] |= (uint8_t)(1u << ((i) % 8u)))


typedef struct tv_upval tv_upval;

typedef struct tv_regfile {
    tv_reg*    regs;
    uint64_t*  null_bits;
    uint32_t   capacity;
    tv_upval*  open_upvalues;
    uint8_t    regs_owned;
} tv_regfile;

typedef enum tv_coroutine_state {
    TV_COROUTINE_CREATED   = 0,
    TV_COROUTINE_RUNNING   = 1,
    TV_COROUTINE_SUSPENDED = 2,
    TV_COROUTINE_FINISHED  = 3,
} tv_coroutine_state;

typedef struct tv_coroutine {
    tv_obj_header       header;
    void*               _reserved_frame;
    tv_regfile          regfile;
    tv_closure*         closure;
    uint32_t            base_index;
    uint8_t             current_max_reg;
    uint16_t            current_func_idx;
    uint32_t*           saved_kbase;
    uint64_t            ip;
    tv_coroutine_state  state;
    tv_regfile*         saved_caller_regfile;
    uint32_t            saved_caller_base_index;
    uint8_t             saved_caller_max_reg;
    uint16_t            saved_caller_func_idx;
    uint32_t*           saved_caller_pc;
    uint32_t*           entry_base;
    uint8_t             entry_max_reg;
} tv_coroutine;

typedef struct tv_uobj {
    tv_obj_header header;
    uintptr_t ptr;
    void (*dealloc)(void*);
} tv_uobj;


#define TV_REGFILE_INITIAL_CAPACITY 512
#define TV_STACK_MAX                (1 << 24)
#define TV_STACK_EXTRA              8
#define TV_FRAME_LINK_SLOTS         2

#define TV_OK               0
/* tv_core.io_request_pending: 1 a request is raised, TV_FFI_FAILED the binding failed the process */
#define TV_FFI_FAILED 2

#define TV_ERR_NO_MEMORY   -1
#define TV_ERR_STACK_OVF   -2

#define FRAME_TYPE_CALL     0
#define FRAME_TYPE_CALL_R   1
#define FRAME_TYPE_CLOSURE  2

#define FRAME_META_DEST     0
#define FRAME_META_MR       1
#define FRAME_META_TYPE     2
#define FRAME_META_FUNC_IDX 4

#define FRAME_STRIDE(max_reg) ((max_reg) + 1 + TV_FRAME_LINK_SLOTS)


struct tv_upval {
    tv_obj_header       header;
    tv_reg*             v;
    tv_reg              closed_val;
    uint8_t             is_open;
    struct tv_upval*    next;
};

int  tv_regfile_init(tv_regfile* rf, uint32_t initial_capacity, int has_bnt);
int  tv_regfile_init_prealloc(tv_regfile* rf, uint32_t initial_capacity, int has_bnt, tv_reg* prebuf);
void tv_regfile_free(tv_regfile* rf);
int  tv_regfile_grow(tv_regfile* rf, uint32_t needed);
/* a register file that could not grow: the process's run error; pc is past the instruction (typev.c) */
void tv_set_grow_error(tv_core* core, const uint32_t* pc, int err);
void tv_ffi_fail(tv_core* core, uint8_t code, const char* msg);
tv_struct* tv_ffi_struct_new(tv_core* core, uint32_t nfields, const uint8_t* kinds);
/* a collection that is due though no allocation started it: one GC step, the top frame scanned
 * conservatively (typev.c) */
void tv_gc_pace_if_due(tv_core* core);

#define TV_NB_WORD(slot)       ((slot) >> 6)
#define TV_NB_BIT(slot)        (1ULL << ((slot) & 63))
#define TV_NB_GET(rf, slot)    ((rf)->null_bits[TV_NB_WORD(slot)] &  TV_NB_BIT(slot))
#define TV_NB_SET(rf, slot)    ((rf)->null_bits[TV_NB_WORD(slot)] |= TV_NB_BIT(slot))
#define TV_NB_CLR(rf, slot)    ((rf)->null_bits[TV_NB_WORD(slot)] &= ~TV_NB_BIT(slot))
#define TV_NB_WORDS(cap)       (((cap) + 63) >> 6)

static inline uint8_t* tv_struct_nullbm(tv_struct* s) {
    return (uint8_t*)(s->data + s->nfields);
}

static inline uint8_t* tv_class_nullbm(tv_class* cls) {
    return cls->data + (size_t)cls->nfields * 8;
}



#define TV_GC_STEP_INTERVAL 64

#define TV_ARRAY_EMBED_MAX_DATA 256

#define TV_RUN_OK       0
#define TV_RUN_ERROR   -1
#define TV_PREEMPT      1
#define TV_BLOCKED      2
#define TV_SINGLE_STEP  4
#define TV_GUARD_STEP   5   /* the C interpreter stopped before a spawn or await: the guard has work around it */

typedef struct tv_core {
    /* Line 0 — what every run reads and writes: the frame, the program
     * counter, the collector, the slice. Line 1 — the run's context and the
     * fields the drain compares when it delivers a completion. Everything
     * after is touched by a call, a select or a coroutine, not by an ordinary
     * run. */
    tv_reg*            base;
    uint32_t*          const_base;
    tv_instruction*    code;
    uint32_t*          resume_pc;
    uint32_t*          gc_saved_pc;
    tv_gc*             gc;
    tv_loaded_program* program;
    int32_t            timeslice;
    int32_t            safepoint_counter;

    struct tv_worker*    current_worker;
    struct tv_scheduler* scheduler;
    struct tv_process*   owner_process;
    struct tv_runtime*   runtime;
    tv_regfile*        active_regfile;
    uint64_t*          G;
    uint8_t            current_max_reg;
    uint8_t            io_request_pending;
    uint16_t           current_func_idx;
    uint16_t           num_globals;
    uint16_t           n_ptr_globals;
    uint8_t            single_step;    /* set by whoever starts a run, before it; never written after a run */
    uint8_t            ffi_base;
    uint8_t            guard_bounce;   /* this run is the C interpreter under the guard; set like single_step */
    uint8_t            _pad0[5];

    tv_io_request      io_req;
    /* Use the existing padding so experimental state does not grow the core
     * or move the surrounding process fields onto different cache lines. */
    void*              arena_pending_msg; /* sealed, before send takes ownership */
    tv_gc*             arena_parent_gc;   /* active message builder's parent heap */

    tv_coroutine*      activeCoroutine;
    _Atomic(tv_pending_adopt_data*) adoption_queue;
    struct tv_select_ctx* select_resume_ctx;
    uint64_t*          bnt_null_bits_cache;
    tv_regfile           *base_regfile;
    void*              _reserved_frame;
    tv_sbuf               catbuf;
} tv_core;



tv_core*  tv_core_init(tv_loaded_program* prog);
void      tv_core_init_embedded(tv_core* core, tv_loaded_program* prog);
void      tv_core_reinit_cached(tv_core* core, tv_loaded_program* prog);
void      tv_core_free(tv_core* core);
int       tv_core_run(tv_core* core);
int       tv_global_publish(tv_core* core, uint16_t d, uint64_t val);

/* A submission refused without parking the process: every
 * result of the call is set. `again` is set when the call runs again after a wait (a socket call
 * on a readiness backend). A numeric result receives the negated EBUSY and the other results are
 * zero. A call that runs again and declares no numeric result (a stream receive) gets the negated
 * EBUSY in place of its descriptor and returns 1: the caller runs it again, where it ends as on a
 * descriptor that is none, with an empty array. Returns 0 when the caller goes on past the call. */
static inline int tv_io_refused_result(tv_core* core, tv_reg* regs, uint8_t nrets, int again) {
    if (core->io_req.result_type == TV_IO_RES_I32 || core->io_req.result_type == TV_IO_RES_I64) {
        regs[0].i64 = -(int64_t)EBUSY;
        for (uint8_t i = 1; i < nrets; i++) regs[i].u64 = 0;
        return 0;
    }
    if (!again || core->io_req.result_type != TV_IO_RES_NONE) return 0;
    regs[0].i64 = -(int64_t)EBUSY;
    return 1;
}

#endif
