
#include "env/process_env.h"
#include "tv_compat.h"
#include "typev.h"
#include "tv_malloc.h"
#include "tv_utf8.h"
#include "tv_str_ops.h"
#include "tvgc.h"
#include "tv_channel.h"
#include "tv_process.h"
#include "tv_adopt.h"
#include "tv_runtime.h"
#include "tv_kill.h"
#include "tv_io_pool.h"
#include "tvobj.h"
#include "tcffi/tvffi_desc.h"
#include "dispatch.h"
#include "vendor/yy.h"
#include "tv_debug.h"
#include "tv_await_trace.h"
#include "tv_share_san.h"
#include "tv_guard_num.h"
#include "vm_asm.h"

#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <inttypes.h>
#include <limits.h>
#include "tv_file.h"
#include <errno.h>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    #define TV_FIND_USE_SSE2 1
    #include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
    #define TV_FIND_USE_NEON 1
    #include <arm_neon.h>
#endif


static inline int64_t tv_cast_f64_i64(double v) {
    if (v != v) return 0;
    if (v >= 9223372036854775808.0) return INT64_MAX;
    if (v < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)v;
}
static inline uint64_t tv_cast_f64_u64(double v) {
    if (!(v > -1.0)) return 0;
    if (v >= 18446744073709551616.0) return UINT64_MAX;
    return (uint64_t)v;
}

static inline int64_t tv_find_first_u8(const uint8_t* d, uint64_t len, uint8_t needle) {
    uint64_t i = 0;
#if defined(TV_FIND_USE_SSE2)
    if (len >= 32) {
        const __m128i v_needle = _mm_set1_epi8((char)needle);
        for (; i + 16 <= len; i += 16) {
            __m128i chunk = _mm_loadu_si128((const __m128i*)(d + i));
            unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(chunk, v_needle));
            if (mask) return (int64_t)(i + (uint64_t)__builtin_ctz(mask));
        }
    }
#elif defined(TV_FIND_USE_NEON)
    if (len >= 32) {
        const uint8x16_t v_needle = vdupq_n_u8(needle);
        for (; i + 16 <= len; i += 16) {
            uint8x16_t chunk = vld1q_u8(d + i);
            uint8x16_t cmp = vceqq_u8(chunk, v_needle);
            uint64_t bits = vget_lane_u64(
                vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(cmp), 4)), 0);
            if (bits) {
                int lane = __builtin_ctzll(bits) >> 2;
                return (int64_t)(i + (uint64_t)lane);
            }
        }
    }
#endif
    for (; i < len; i++) {
        if (d[i] == needle) return (int64_t)i;
    }
    return -1;
}

static inline int64_t tv_find_first_u32(const uint32_t* d, uint64_t len, uint32_t needle) {
    uint64_t i = 0;
#if defined(TV_FIND_USE_SSE2)
    if (len >= 16) {
        const __m128i v_needle = _mm_set1_epi32((int)needle);
        for (; i + 4 <= len; i += 4) {
            __m128i chunk = _mm_loadu_si128((const __m128i*)(d + i));
            unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi32(chunk, v_needle));
            if (mask) return (int64_t)(i + (uint64_t)(__builtin_ctz(mask) >> 2));
        }
    }
#elif defined(TV_FIND_USE_NEON)
    if (len >= 16) {
        const uint32x4_t v_needle = vdupq_n_u32(needle);
        for (; i + 4 <= len; i += 4) {
            uint32x4_t chunk = vld1q_u32(d + i);
            uint32x4_t cmp = vceqq_u32(chunk, v_needle);
            uint64_t bits = vget_lane_u64(vreinterpret_u64_u16(vshrn_n_u32(cmp, 4)), 0);
            if (bits) {
                int lane = __builtin_ctzll(bits) >> 4;
                return (int64_t)(i + (uint64_t)lane);
            }
        }
    }
#endif
    for (; i < len; i++) {
        if (d[i] == needle) return (int64_t)i;
    }
    return -1;
}

static inline int64_t tv_find_first_u64(const uint64_t* d, uint64_t len, uint64_t needle) {
    uint64_t i = 0;
#if defined(TV_FIND_USE_SSE2)
    if (len >= 8) {
        const __m128i v_needle = _mm_set1_epi64x((long long)needle);
        for (; i + 2 <= len; i += 2) {
            __m128i chunk = _mm_loadu_si128((const __m128i*)(d + i));
            __m128i eq = _mm_cmpeq_epi32(chunk, v_needle);
            unsigned mask = (unsigned)_mm_movemask_epi8(eq);
            if ((mask & 0x00FF) == 0x00FF) return (int64_t)(i + 0);
            if ((mask & 0xFF00) == 0xFF00) return (int64_t)(i + 1);
        }
    }
#elif defined(TV_FIND_USE_NEON)
    if (len >= 8) {
        const uint64x2_t v_needle = vdupq_n_u64(needle);
        for (; i + 2 <= len; i += 2) {
            uint64x2_t chunk = vld1q_u64(d + i);
            uint64x2_t cmp = vceqq_u64(chunk, v_needle);
            if (vgetq_lane_u64(cmp, 0)) return (int64_t)(i + 0);
            if (vgetq_lane_u64(cmp, 1)) return (int64_t)(i + 1);
        }
    }
#endif
    for (; i < len; i++) {
        if (d[i] == needle) return (int64_t)i;
    }
    return -1;
}

static inline int64_t tv_find_first_str(const uint64_t* d, uint64_t len,
                                        tv_string* needle) {
    for (uint64_t i = 0; i < len; i++) {
        tv_string* s = (tv_string*)(uintptr_t)d[i];
        if (needle == NULL || s == NULL) {
            if (s == needle) return (int64_t)i;
            continue;
        }
        if (s->len == needle->len &&
            (needle->len == 0 ||
             memcmp(s->data, needle->data, needle->len) == 0)) {
            return (int64_t)i;
        }
    }
    return -1;
}


#if defined(TV_TESTING) || defined(TV_DEBUG_COUNTERS)
static _Atomic uint64_t dbg_select_resume_count = 0;
static _Atomic uint64_t dbg_select_wait_blocked = 0;
static _Atomic uint64_t dbg_select_wait_nonblocked = 0;
#define TV_SELECT_COUNT(counter) atomic_fetch_add_explicit(&(counter), 1, memory_order_relaxed)
#else
#define TV_SELECT_COUNT(counter) ((void)0)
#endif

#ifdef TV_AWAIT_TRACE
#define TV_TRACE_RING_SIZE      32768u
#define TV_FORCE_WAKE_RING_SIZE 256u

typedef struct {
    uint64_t seq;
    uint64_t wrapper;
    uint64_t result;
    uint32_t w_pid;
    uint8_t  state;
    uint8_t  immortal;
} tv_trace_entry;

typedef struct {
    uint64_t seq;
    uint64_t wrapper;
    uint32_t parent_pid;
    uint8_t  path;
} tv_await_exit_entry;

typedef struct {
    uint64_t seq;
    uint32_t target_pid;
    uint32_t kill_flags;
    uint32_t old_state;
    uint32_t target_awaiter_status_reg;
    char     site[16];
} tv_force_wake_entry;

typedef struct {
    uint64_t seq;
    uint64_t wrapper;
    uint32_t child_pid;
    uint32_t parent_pid;
    uint32_t status_reg;
    uint32_t exit_status;
} tv_deliver_wake_entry;

int tv_await_trace_enabled = 0;
static tv_trace_entry        tv_trace_ring[TV_TRACE_RING_SIZE];
static tv_await_exit_entry   tv_await_ring[TV_TRACE_RING_SIZE];
static tv_deliver_wake_entry tv_deliver_wake_ring[TV_TRACE_RING_SIZE];
static tv_force_wake_entry   tv_force_wake_ring[TV_FORCE_WAKE_RING_SIZE];
static _Atomic uint64_t tv_trace_seq_next        = 0;
static _Atomic uint64_t tv_await_seq_next        = 0;
static _Atomic uint64_t tv_deliver_wake_seq_next = 0;
static _Atomic uint64_t tv_force_wake_seq_next   = 0;

void tv_trace_ring_record(uint64_t wrapper, uint64_t result,
                          uint8_t state, uint8_t immortal, uint32_t w_pid) {
    if (!tv_await_trace_enabled) return;
    uint64_t seq = atomic_fetch_add_explicit(&tv_trace_seq_next, 1, memory_order_relaxed);
    tv_trace_entry* e = &tv_trace_ring[seq % TV_TRACE_RING_SIZE];
    e->seq = seq; e->wrapper = wrapper; e->result = result;
    e->w_pid = w_pid; e->state = state; e->immortal = immortal;
}

void tv_await_ring_record(uint64_t wrapper, uint8_t path, uint32_t parent_pid) {
    if (!tv_await_trace_enabled) return;
    uint64_t seq = atomic_fetch_add_explicit(&tv_await_seq_next, 1, memory_order_relaxed);
    tv_await_exit_entry* e = &tv_await_ring[seq % TV_TRACE_RING_SIZE];
    e->seq = seq; e->wrapper = wrapper; e->parent_pid = parent_pid; e->path = path;
}

void tv_deliver_wake_ring_record(uint64_t wrapper, uint32_t child_pid,
                                  uint32_t parent_pid, uint32_t status_reg,
                                  uint32_t exit_status) {
    if (!tv_await_trace_enabled) return;
    uint64_t seq = atomic_fetch_add_explicit(&tv_deliver_wake_seq_next, 1, memory_order_relaxed);
    tv_deliver_wake_entry* e = &tv_deliver_wake_ring[seq % TV_TRACE_RING_SIZE];
    e->seq = seq; e->wrapper = wrapper; e->child_pid = child_pid;
    e->parent_pid = parent_pid; e->status_reg = status_reg; e->exit_status = exit_status;
}

void tv_force_wake_ring_record(const char* site, uint32_t target_pid,
                                uint32_t kill_flags, uint32_t old_state,
                                uint32_t target_awaiter_status_reg) {
    if (!tv_await_trace_enabled) return;
    uint64_t seq = atomic_fetch_add_explicit(&tv_force_wake_seq_next, 1, memory_order_relaxed);
    tv_force_wake_entry* e = &tv_force_wake_ring[seq % TV_FORCE_WAKE_RING_SIZE];
    e->seq = seq; e->target_pid = target_pid; e->kill_flags = kill_flags;
    e->old_state = old_state; e->target_awaiter_status_reg = target_awaiter_status_reg;
    size_t n = 0;
    while (site[n] && n < sizeof(e->site) - 1) { e->site[n] = site[n]; n++; }
    e->site[n] = 0;
}

static void tv_await_trace_dump(void) {
    if (!tv_await_trace_enabled) return;
    int pid = getpid();
    uint64_t total, start;
    total = atomic_load_explicit(&tv_trace_seq_next, memory_order_relaxed);
    start = (total > TV_TRACE_RING_SIZE) ? (total - TV_TRACE_RING_SIZE) : 0;
    fprintf(stderr, "RING_DUMP pid=%d total=%llu dumping_from=%llu\n",
            pid, (unsigned long long)total, (unsigned long long)start);
    for (uint64_t s = start; s < total; s++) {
        tv_trace_entry e = tv_trace_ring[s % TV_TRACE_RING_SIZE];
        if (e.seq != s) continue;
        fprintf(stderr,
            "RING seq=%llu wrapper=0x%llx result=%llu state=%u imm=%u w_pid=%u\n",
            (unsigned long long)e.seq, (unsigned long long)e.wrapper,
            (unsigned long long)e.result, e.state, e.immortal, e.w_pid);
    }
    total = atomic_load_explicit(&tv_await_seq_next, memory_order_relaxed);
    start = (total > TV_TRACE_RING_SIZE) ? (total - TV_TRACE_RING_SIZE) : 0;
    fprintf(stderr, "AWAIT_DUMP pid=%d total=%llu dumping_from=%llu\n",
            pid, (unsigned long long)total, (unsigned long long)start);
    for (uint64_t s = start; s < total; s++) {
        tv_await_exit_entry e = tv_await_ring[s % TV_TRACE_RING_SIZE];
        if (e.seq != s) continue;
        fprintf(stderr,
            "AWAIT seq=%llu wrapper=0x%llx parent_pid=%u path=%u\n",
            (unsigned long long)e.seq, (unsigned long long)e.wrapper,
            e.parent_pid, e.path);
    }
    total = atomic_load_explicit(&tv_deliver_wake_seq_next, memory_order_relaxed);
    start = (total > TV_TRACE_RING_SIZE) ? (total - TV_TRACE_RING_SIZE) : 0;
    fprintf(stderr, "DW_DUMP pid=%d total=%llu dumping_from=%llu\n",
            pid, (unsigned long long)total, (unsigned long long)start);
    for (uint64_t s = start; s < total; s++) {
        tv_deliver_wake_entry e = tv_deliver_wake_ring[s % TV_TRACE_RING_SIZE];
        if (e.seq != s) continue;
        fprintf(stderr,
            "DW seq=%llu wrapper=0x%llx child_pid=%u parent_pid=%u status_reg=%u exit_status=%u\n",
            (unsigned long long)e.seq, (unsigned long long)e.wrapper,
            e.child_pid, e.parent_pid, e.status_reg, e.exit_status);
    }
    total = atomic_load_explicit(&tv_force_wake_seq_next, memory_order_relaxed);
    start = (total > TV_FORCE_WAKE_RING_SIZE) ? (total - TV_FORCE_WAKE_RING_SIZE) : 0;
    fprintf(stderr, "FW_DUMP pid=%d total=%llu\n", pid, (unsigned long long)total);
    for (uint64_t s = start; s < total; s++) {
        tv_force_wake_entry e = tv_force_wake_ring[s % TV_FORCE_WAKE_RING_SIZE];
        if (e.seq != s) continue;
        fprintf(stderr,
            "FW seq=%llu site=%s target_pid=%u old_state=%u kill_flags=0x%x status_reg=%u\n",
            (unsigned long long)e.seq, e.site, e.target_pid,
            e.old_state, e.kill_flags, e.target_awaiter_status_reg);
    }
}

__attribute__((constructor)) static void tv_await_trace_init(void) {
    tv_await_trace_enabled = tv_env_has("TV_AWAIT_TRACE_ENABLED");
    if (tv_await_trace_enabled) atexit(tv_await_trace_dump);
}
#endif

#define ARR_BOUNDS(arr, idx) do {                    \
    if (TV_UNLIKELY((uint64_t)(idx) >= (arr)->len)) { \
        tv_set_index_oob_error(core, pc, (uint64_t)(idx), (arr)->len); \
        return -1;                                    \
    } } while (0)

#define ARR_LOAD(reg, base, idx, esz) do {       \
    uint64_t _arr_idx = (idx);                    \
    (reg).u64 = 0;                                \
    switch (esz) {                                \
    case 8: (reg).u64 = ((uint64_t*)(base))[_arr_idx]; break; \
    case 4: (reg).u32 = ((uint32_t*)(base))[_arr_idx]; break; \
    case 2: (reg).u16 = ((uint16_t*)(base))[_arr_idx]; break; \
    case 1: (reg).u8  = ((uint8_t*) (base))[_arr_idx]; break; \
    }                                             \
} while(0)

#define ARR_STORE(base, idx, reg, esz) do {       \
    switch (esz) {                                \
    case 8: ((uint64_t*)(base))[(idx)] = (reg).u64; break; \
    case 4: ((uint32_t*)(base))[(idx)] = (reg).u32; break; \
    case 2: ((uint16_t*)(base))[(idx)] = (reg).u16; break; \
    case 1: ((uint8_t*) (base))[(idx)] = (reg).u8;  break; \
    }                                             \
} while(0)

#define TV_REF_STORE(obj, slot, val, store) do {                                   \
    uint8_t rs_v_ = tvgc_hdr_load(obj);                                            \
    if (__builtin_expect(!!(rs_v_ & TVGC_GRAY_BIT), 1)) { store; }                 \
    else {                                                                         \
        if (TV_UNLIKELY(rs_v_ & TVGC_SHARED_BIT))                                  \
            TV_GUARD_REF(obj, slot, val);                                          \
        store;                                                                     \
        tvgc_barrier_slow(core->gc, (void*)(obj));                                 \
    }                                                                              \
} while (0)

#define ARR_STORE_IMM(base, idx, val, esz) do {   \
    switch (esz) {                                \
    case 8: ((uint64_t*)(base))[(idx)] = (uint64_t)(val); break; \
    case 4: ((uint32_t*)(base))[(idx)] = (uint32_t)(val); break; \
    case 2: ((uint16_t*)(base))[(idx)] = (uint16_t)(val); break; \
    case 1: ((uint8_t*) (base))[(idx)] = (uint8_t) (val); break; \
    }                                             \
} while(0)




int tv_regfile_init(tv_regfile* rf, uint32_t initial_capacity, int has_bnt) {
    if (initial_capacity == 0) initial_capacity = TV_REGFILE_INITIAL_CAPACITY;
    uint32_t alloc_cap = initial_capacity + TV_STACK_EXTRA;

    rf->regs = TV_MALLOC(alloc_cap * sizeof(tv_reg));
    rf->regs_owned = 1;
    if (!rf->regs) return TV_ERR_NO_MEMORY;

    if (has_bnt) {
        rf->null_bits = TV_CALLOC(TV_NB_WORDS(alloc_cap), sizeof(uint64_t));
        if (!rf->null_bits) {
            TV_FREE(rf->regs);
            rf->regs = NULL;
            return TV_ERR_NO_MEMORY;
        }
    } else {
        rf->null_bits = NULL;
    }

    rf->capacity = initial_capacity;
    rf->open_upvalues = NULL;
    return TV_OK;
}

void tv_regfile_free(tv_regfile* rf) {
    if (!rf) return;
    if (rf->regs_owned) TV_FREE(rf->regs);
    rf->regs = NULL;
    TV_FREE(rf->null_bits);
    rf->null_bits = NULL;
    rf->capacity = 0;
    rf->open_upvalues = NULL;
}

int tv_regfile_init_prealloc(tv_regfile* rf, uint32_t initial_capacity, int has_bnt, tv_reg* prebuf) {
    if (initial_capacity == 0) initial_capacity = TV_REGFILE_INITIAL_CAPACITY;
    uint32_t alloc_cap = initial_capacity + TV_STACK_EXTRA;
    rf->regs = prebuf;
    rf->regs_owned = 0;
    if (has_bnt) {
        rf->null_bits = TV_CALLOC(TV_NB_WORDS(alloc_cap), sizeof(uint64_t));
        if (!rf->null_bits) { rf->regs = NULL; return TV_ERR_NO_MEMORY; }
    } else {
        rf->null_bits = NULL;
    }
    rf->capacity = initial_capacity;
    rf->open_upvalues = NULL;
    return 0;
}

int tv_regfile_grow(tv_regfile* rf, uint32_t needed) {
    uint32_t old_cap = rf->capacity;
    uint32_t new_cap = old_cap;
    while (new_cap < needed) {
        if (new_cap > TV_STACK_MAX / 2) {
            if (needed <= TV_STACK_MAX) { new_cap = needed; break; }
            return TV_ERR_STACK_OVF;
        }
        new_cap *= 2;
    }
    if (new_cap > TV_STACK_MAX) new_cap = TV_STACK_MAX;
    if (needed > TV_STACK_MAX) return TV_ERR_STACK_OVF;

    uint32_t alloc_cap = new_cap + TV_STACK_EXTRA;

    uint64_t* staged_nb = NULL;
    if (rf->null_bits) {
        uint32_t old_words = TV_NB_WORDS(old_cap + TV_STACK_EXTRA);
        uint32_t new_words = TV_NB_WORDS(alloc_cap);
        staged_nb = TV_MALLOC(new_words * sizeof(uint64_t));
        if (!staged_nb) return TV_ERR_NO_MEMORY;
        memcpy(staged_nb, rf->null_bits, old_words * sizeof(uint64_t));
        if (new_words > old_words) {
            memset(&staged_nb[old_words], 0, (new_words - old_words) * sizeof(uint64_t));
        }
    }

    tv_reg* old_regs = rf->regs;

    tv_reg* new_regs = TV_ALIGNED_ALLOC_AT(4096, alloc_cap * sizeof(tv_reg),
                                           TV_REGFILE_RESIDUE);
    ptrdiff_t reg_delta = (char*)new_regs - (char*)old_regs;
    if (new_regs) {
        memcpy(new_regs, old_regs, (size_t)(old_cap + TV_STACK_EXTRA) * sizeof(tv_reg));
        if (rf->regs_owned) TV_FREE(old_regs);
        rf->regs_owned = 1;
    }
    if (!new_regs) {
        TV_FREE(staged_nb);
        return TV_ERR_NO_MEMORY;
    }

    if (staged_nb) {
        TV_FREE(rf->null_bits);
        rf->null_bits = staged_nb;
    }
    rf->regs     = new_regs;
    rf->capacity = new_cap;

    for (tv_upval* uv = rf->open_upvalues; uv; uv = uv->next) {
        uv->v = (tv_reg*)((char*)uv->v + reg_delta);
    }
    return TV_OK;
}



tv_core* tv_core_init(tv_loaded_program* prog) {
    if (tv_program_build_literals(prog) < 0) return NULL;
    tv_core* core = TV_CALLOC(1, sizeof(tv_core));
    if (!core) return NULL;

    core->program = prog;

    core->gc = tv_gc_init();
    if (!core->gc) {
        fprintf(stderr, "typev: failed to initialize GC\n");
        TV_FREE(core);
        return NULL;
    }


    core->num_globals = prog->num_globals;
    core->n_ptr_globals = prog->n_ptr_globals;
    if (core->num_globals > 0) {
        core->G = TV_CALLOC(core->num_globals, sizeof(uint64_t));
    }

    if (prog->entry_func_index < prog->num_functions) {
        tv_loaded_function* entry = &prog->functions[prog->entry_func_index];
        core->const_base  = TV_FN_KBASE(prog, entry);
        core->code        = (tv_instruction*)entry->base;

        tv_regfile* rf = TV_MALLOC(sizeof(tv_regfile));
        if (!rf) {
            tv_gc_destroy(core->gc);
            TV_FREE(core);
            return NULL;
        }
        tv_regfile_init(rf, TV_REGFILE_INITIAL_CAPACITY, prog->has_bnt);
        core->active_regfile   = rf;
        core->base_regfile     = rf;
        core->bnt_null_bits_cache = rf->null_bits;
        core->current_max_reg  = entry->max_reg;
        core->current_func_idx = (uint16_t)prog->entry_func_index;
        core->base             = rf->regs;
    }

    core->activeCoroutine = NULL;

    core->safepoint_counter = TV_GC_STEP_INTERVAL;
    core->timeslice = INT32_MAX;
    atomic_store(&core->adoption_queue, NULL);
    core->resume_pc = NULL;
    core->scheduler = NULL;
    core->current_worker = NULL;
    core->owner_process = NULL;
    core->runtime = NULL;
    core->select_resume_ctx = NULL;


    return core;
}

void tv_core_init_embedded(tv_core* core, tv_loaded_program* prog) {
    /* Programs from the loader arrive with their literals built; a hand-built
     * one (tests) gets them here, before any second core can exist. */
    if (TV_UNLIKELY(!prog->literals)) tv_program_build_literals(prog);
    core->program = prog;
    core->catbuf.b = NULL;
    core->catbuf.e = NULL;
    core->ffi_base = 0;
    core->arena_parent_gc = NULL; core->arena_pending_msg = NULL;

    core->gc = NULL;

    core->_reserved_frame = NULL;
    core->base = NULL;
    core->code = NULL;
    core->const_base = NULL;

    core->active_regfile   = NULL;
    core->base_regfile     = NULL;
    core->current_max_reg  = 0;
    core->current_func_idx = 0;
    core->gc_saved_pc      = NULL;

    core->G = NULL;
    core->num_globals = 0;
    core->n_ptr_globals = 0;

    core->activeCoroutine = NULL;

    core->safepoint_counter = TV_GC_STEP_INTERVAL;
    core->timeslice = INT32_MAX;
    atomic_store_explicit(&core->adoption_queue, NULL, memory_order_relaxed);
    core->resume_pc = NULL;
    core->scheduler = NULL;
    core->current_worker = NULL;
    core->owner_process = NULL;
    core->runtime = NULL;
    core->select_resume_ctx = NULL;

    memset(&core->io_req, 0, sizeof(core->io_req));
    core->io_request_pending = 0;

    core->single_step = 0;
    core->guard_bounce = 0;

}

void tv_core_reinit_cached(tv_core* core, tv_loaded_program* prog) {
    core->program = prog;
    core->ffi_base = 0;
    core->arena_parent_gc = NULL; core->arena_pending_msg = NULL;
    core->activeCoroutine = NULL;
    core->gc_saved_pc = NULL;

    core->safepoint_counter = TV_GC_STEP_INTERVAL;
    core->timeslice = INT32_MAX;
#ifdef TVGC_VERIFY
    if (atomic_load_explicit(&core->adoption_queue, memory_order_relaxed)) {
        fprintf(stderr, "tvgc: a recycled core still holds an adoption "
                        "queue -- the finalize drain was bypassed\n");
        abort();
    }
#endif
    atomic_store_explicit(&core->adoption_queue, NULL, memory_order_relaxed);
    core->resume_pc = NULL;
    core->current_worker = NULL;
    core->select_resume_ctx = NULL;

    memset(&core->io_req, 0, sizeof(core->io_req));
    core->io_request_pending = 0;

    core->single_step = 0;
    core->guard_bounce = 0;

}

void tv_core_free(tv_core* core) {
    if (!core) return;

    tv_message_abort(core);
    TV_FREE(core->G);
    TV_FREE(core->catbuf.b);

    if (core->active_regfile) {
        tv_regfile_free(core->active_regfile);
        TV_FREE(core->active_regfile);
        core->active_regfile = NULL;
        core->base_regfile   = NULL;
    }

    if (core->gc) {
        tv_gc_destroy(core->gc);
    }

    TV_FREE(core);
}


static inline tv_string* str_cat_buf(tv_core* core, tv_string* lhs,
                                     const void* rhs_data, size_t rhs_len,
                                     uint64_t rhs_char_count) {
    tv_gc* gc = core->gc;
    uint64_t lhs_len = lhs->len;
    uint64_t new_len = lhs_len + rhs_len;
    uint64_t new_cc = lhs->char_count + rhs_char_count;
    tv_string* res;
    /* Not interned (see tv_str_intern_finish), so nothing needs the bytes
     * before the cell exists: allocate and copy each side once. */
    res = (tv_string*)tv_gc_alloc(gc, sizeof(tv_string) + new_len + 1, TV_OBJ_STRING);
    if (!res) return NULL;
    res->len = new_len;
    res->char_count = new_cc;
    res->data = (uint8_t*)(res + 1);
    memcpy(res->data, lhs->data, lhs_len);
    memcpy(res->data + lhs_len, rhs_data, rhs_len);
    res->data[new_len] = '\0';
    res->hash = 0;
    return res;
}


/* An await that would park inside a `when` body fails the owner instead: an owner never waits.
 * Called with the handle's await lock held. */
#define BODY_AWAIT_GUARD(proc, wrapper)                                               \
    if ((proc) && (proc)->in_body) {                                                  \
        atomic_store_explicit(&(wrapper)->await_lock, 0, memory_order_release);       \
        tv_set_body_wait_error((proc), "await");                                      \
        return TV_RUN_ERROR;                                                          \
    }

static inline int tv_kill_exit(tv_process* self) {
    if (self->error_code == TV_ERR_NONE) self->error_code = TV_ERR_LINK_CASCADE;   /* keep an error already set */
    self->result_is_ptr = 0;
    self->result_is_null = 0;
    self->result.u64 = 0;
    return TV_RUN_ERROR;
}

/* A collection that is due but that no allocation started: a process that only receives pays
 * for its foreign references here (tv_process.c, foreign_ref_charge), at a loop's safepoint and
 * when the scheduler runs it again after it slept on a receive. Neither place has a map, so
 * the top frame is scanned conservatively. */
void tv_gc_pace_if_due(tv_core* core) {
    if (core->gc && core->gc->alloc_trip <= 0) {
        core->gc_saved_pc = NULL;
        tvgc_pace(core->gc);
    }
}

__attribute__((cold, noinline))
int tv_safepoint_slow(tv_core* core) {

    if (!core->owner_process) {
        core->safepoint_counter = TV_GC_STEP_INTERVAL;
        return 0;
    }

    tv_check_pending_adoption(core);

    {
        tv_process* self = (tv_process*)core->owner_process;
        uint8_t flags = ps_kill_flags(tv_ps_load(&self->packed_state));
        if (flags != 0) {
            TV_DBG("[DBG][safepoint] pid=%u kill_flags=0x%02x\n", self->pid, flags);
        }
        if (flags & TV_KILL_FATAL)
            return tv_kill_exit(self);
    }

    tv_gc_pace_if_due(core);

    core->timeslice -= TV_GC_STEP_INTERVAL;
    if (core->timeslice <= 0) {
        return TV_PREEMPT;
    }

    int32_t next = core->timeslice < TV_GC_STEP_INTERVAL
                 ? core->timeslice : TV_GC_STEP_INTERVAL;
    core->safepoint_counter = next;
    return 0;
}


static inline void wrapper_release_pid_ref(tv_proc_wrapper* wrapper,
                                            void* runtime);

/* No child owns this handle or needs it pinned. Its message belongs to
 * the ordinary handle finalizer, and lookup of TV_PID_NONE always misses. */
tv_proc_wrapper* tv_proc_table_full(tv_core* core) {
    static const char message[] = "process table full";
    tv_proc_wrapper* w = tv_gc_calloc(core->gc, sizeof(*w), TV_OBJ_PROC_HANDLE);
    if (!w || !tvgc_register_finalizer(core->gc, w)) return NULL;
    w->error_msg = TV_MALLOC(sizeof(message));
    if (!w->error_msg) return NULL;
    memcpy(w->error_msg, message, sizeof(message));
    w->error_msg_len = sizeof(message) - 1;
    w->pid = TV_PID_NONE;
    w->public_pid = 0;
    w->guard_generation = 0;
    w->exit_status = w->exit_crashed = 1;
    w->error_code = w->exit_code_raw = TV_ERR_SYSTEM_LIMIT;
    atomic_store_explicit(&w->state, TV_PROC_WRAPPER_COMPLETED, memory_order_release);
    return w;
}

__attribute__((noinline))
tv_proc_wrapper* proc_wrapper_alloc_init(tv_core* core, tv_process* child) {
#ifdef TV_CHAOS_HOOKS
    /* TV_CHAOS_HANDLE_FAIL=n fails the first n handle allocations, so the
     * out-of-memory paths of PROC_RUN_AWAIT and tv_op_proc_start can be run. */
    static _Atomic int chaos_fail_left = -1;
    int left = atomic_load_explicit(&chaos_fail_left, memory_order_relaxed);
    if (left < 0) {
        left = tv_env_int("TV_CHAOS_HANDLE_FAIL", 0);
        atomic_store_explicit(&chaos_fail_left, left, memory_order_relaxed);
    }
    if (left > 0 && atomic_fetch_sub_explicit(&chaos_fail_left, 1, memory_order_relaxed) > 0)
        return NULL;
#endif
    tv_proc_wrapper* wrapper = (tv_proc_wrapper*)tv_gc_calloc(
        core->gc, sizeof(tv_proc_wrapper), TV_OBJ_PROC_HANDLE);
    if (TV_UNLIKELY(!wrapper)) return NULL;
    atomic_store_explicit(&wrapper->state, TV_PROC_WRAPPER_RUNNING,
                          memory_order_relaxed);
    atomic_store_explicit(&wrapper->await_lock, 0,
                          memory_order_relaxed);
    wrapper->pid = child->pid;
    wrapper->public_pid = child->public_pid;
    wrapper->guard_generation = child->guard_generation;
    {
        tv_runtime* rt = (tv_runtime*)core->runtime;
        tv_pid_ref_inc(&rt->pid_table, child->pid);
        wrapper->pid_gen = child->pid_gen;
    }
    atomic_store_explicit(&wrapper->pid_ref_held, 1, memory_order_relaxed);
    child->wrapper = wrapper;
    if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, wrapper))) {
        child->wrapper = NULL;
        wrapper_release_pid_ref(wrapper, core->runtime);
        return NULL;
    }
    if (TV_UNLIKELY(!tvgc_note_immortal(core->gc, wrapper))) {
        child->wrapper = NULL;
        wrapper_release_pid_ref(wrapper, core->runtime);
        return NULL;
    }
    return wrapper;
}

static inline void wrapper_release_pid_ref(tv_proc_wrapper* wrapper,
                                            void* runtime) {
    if (atomic_exchange_explicit(&wrapper->pid_ref_held, 0,
                                  memory_order_acq_rel)) {
        tv_runtime* rt = (tv_runtime*)runtime;
        if (rt) {
            tv_pid_ref_dec(rt, wrapper->pid);
        }
    }
}

static inline void wrapper_release_pid_ref_w(tv_proc_wrapper* wrapper,
                                              void* runtime,
                                              struct tv_worker* worker) {
    if (atomic_exchange_explicit(&wrapper->pid_ref_held, 0,
                                  memory_order_acq_rel)) {
        tv_runtime* rt = (tv_runtime*)runtime;
        if (rt) {
            tv_pid_ref_dec_w(rt, wrapper->pid, worker);
        }
    }
}

static inline void tv_await_join(tv_proc_wrapper* wrapper,
                                 tv_process* this_proc,
                                 uint8_t status_reg) {
    this_proc->await_reg = status_reg;
    this_proc->await_next = wrapper->awaiters;
    wrapper->awaiters = this_proc;
    atomic_store_explicit(&this_proc->await_on, wrapper, memory_order_relaxed);
}

static inline int tv_await_recheck(tv_proc_wrapper* wrapper,
                                    tv_process* this_proc,
                                    uint8_t status_reg,
                                    tv_reg* R) {
    if (atomic_load_explicit(&wrapper->state, memory_order_acquire)
            != TV_PROC_WRAPPER_COMPLETED) {
        return 0;
    }
    if (tv_ps_claim(&this_proc->packed_state, TV_PROC_WAITING_JOIN, TV_PROC_RUNNING, true, NULL)) {
        R[status_reg].u64 = (uint64_t)wrapper->exit_status;
        while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                         memory_order_acquire)) {
            tv_cpu_pause();
        }
        atomic_store_explicit(&wrapper->header._gc_immortal, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&wrapper->await_lock, 0,
                              memory_order_release);
        return 1;
    }
    return 0;
}


#ifdef TV_CRASH_TRACE
#include <signal.h>
_Thread_local volatile const uint32_t* g_tv_dbg_pc = 0;
_Thread_local void* volatile g_tv_dbg_core = 0;
static _Thread_local unsigned g_tv_dbg_fn = 0xFFFFFFFFu;
static _Thread_local const uint32_t* g_tv_dbg_lo = 0;
static _Thread_local const uint32_t* g_tv_dbg_hi = 0;
static _Thread_local int g_tv_dbg_fired = 0;
void tv_dbg_step(void* corev, const uint32_t* curpc) {
    tv_core* c = (tv_core*)corev;
    unsigned fi = c->current_func_idx;
    if (fi != g_tv_dbg_fn) {
        g_tv_dbg_fn = fi;
        if (c->program && fi < c->program->num_functions) {
            tv_loaded_function* fn = &c->program->functions[fi];
            g_tv_dbg_lo = fn->base; g_tv_dbg_hi = fn->base + fn->code_size;
        } else { g_tv_dbg_lo = 0; g_tv_dbg_hi = 0; }
    }
    if (g_tv_dbg_lo && (curpc < g_tv_dbg_lo || curpc >= g_tv_dbg_hi)) {
        if (g_tv_dbg_fired++ < 8) {
            int land = -1; long loff = -1;
            if (c->program) for (unsigned i = 0; i < c->program->num_functions; i++) {
                tv_loaded_function* f = &c->program->functions[i];
                if (curpc >= f->base && curpc < f->base + f->code_size) { land = (int)i; loff = (long)(curpc - f->base); break; }
            }
            const uint32_t* pv = (const uint32_t*)g_tv_dbg_pc;
            unsigned pw = pv ? *pv : 0;
            long pvoff = (pv && g_tv_dbg_lo) ? (long)(pv - (c->program->functions[fi].base)) : -1;
            fprintf(stderr,
                "PCESCAPE cur_func=%u escaped to func=%d off=%ld | PREV inst=0x%08x prev_off=%ld op=%u a=%u b=%u c=%u d=%u\n",
                fi, land, loff, pw, pvoff,
                (unsigned)(pw & 0xFF), (unsigned)((pw>>8)&0xFF), (unsigned)((pw>>16)&0xFF),
                (unsigned)((pw>>24)&0xFF), (unsigned)((pw>>16)&0xFFFF));
            fflush(stderr);
        }
    }
}
static void tv_crash_handler(int sig) {
    if (g_tv_dbg_core && g_tv_dbg_pc) {
        tv_core* c = (tv_core*)g_tv_dbg_core;
        uint32_t w = *g_tv_dbg_pc;
        int real = -1; long off = -1;
        if (c->program) {
            for (unsigned i = 0; i < c->program->num_functions; i++) {
                tv_loaded_function* fn = &c->program->functions[i];
                if (g_tv_dbg_pc >= fn->base && g_tv_dbg_pc < fn->base + fn->code_size) {
                    real = (int)i; off = (long)(g_tv_dbg_pc - fn->base); break;
                }
            }
        }
        fprintf(stderr,
            "\n*** VM CRASH sig=%d cur_func=%u REAL_func=%d pc_off=%ld inst=0x%08x  op=%u a=%u b=%u c=%u\n",
            sig, c->current_func_idx, real, off, w,
            (unsigned)(w & 0xFF), (unsigned)((w >> 8) & 0xFF),
            (unsigned)((w >> 16) & 0xFF), (unsigned)((w >> 24) & 0xFF));
        tv_reg* R = c->base;
        if (R) {
            fprintf(stderr, "    R0=0x%lx R1=0x%lx R2=0x%lx R3=0x%lx\n",
                (unsigned long)R[0].ptr, (unsigned long)R[1].ptr,
                (unsigned long)R[2].ptr, (unsigned long)R[3].ptr);
            fprintf(stderr, "    R4=0x%lx R5=0x%lx R6=0x%lx R7=0x%lx R8=0x%lx\n",
                (unsigned long)R[4].ptr, (unsigned long)R[5].ptr,
                (unsigned long)R[6].ptr, (unsigned long)R[7].ptr, (unsigned long)R[8].ptr);
            tv_reg* fb = R;
            tv_reg* lo = c->active_regfile ? c->active_regfile->regs : 0;
            for (int depth = 0; depth < 8 && lo && fb - lo >= 3; depth++) {
                uint8_t* meta = (uint8_t*)&fb[-1].u64;
                uint16_t cf; memcpy(&cf, &meta[FRAME_META_FUNC_IDX], 2);
                uint8_t cmr = meta[FRAME_META_MR];
                uint64_t spc = fb[-2].u64;
                if (spc == 0) { fprintf(stderr, "    caller[%d]: <root>\n", depth); break; }
                fprintf(stderr, "    caller[%d]: func=%u mr=%u\n", depth, cf, cmr);
                fb = fb - FRAME_STRIDE(cmr);
            }
        }
        fflush(stderr);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
#endif

void tv_set_null_deref_error(tv_core* core, const uint32_t* pc) {
    const uint32_t* at = pc ? pc : (core->gc_saved_pc ? core->gc_saved_pc + 1 : NULL);
    int ia_fn = -1; long ia_off = -1;
    if (core->program && at) {
        for (unsigned i = 0; i < core->program->num_functions; i++) {
            tv_loaded_function* fn = &core->program->functions[i];
            if (at > fn->base && at <= fn->base + fn->code_size) {
                ia_fn = (int)i; ia_off = (long)(at - 1 - fn->base); break;
            }
        }
    }
    fprintf(stderr,
            "typev: illegal access: null dereference (function #%d, pc %ld)\n",
            ia_fn, ia_off);
    if (core->owner_process) {
        tv_process* p = (tv_process*)core->owner_process;
        p->error_code = TV_ERR_NULL_DEREF;
        if (!p->error_msg) {
            char ia_buf[96];
            int n = snprintf(ia_buf, sizeof ia_buf,
                             "illegal access: null dereference (function #%d, pc %ld)",
                             ia_fn, ia_off);
            if (n > 0) {
                p->error_msg = TV_MALLOC((size_t)n + 1);
                if (p->error_msg) {
                    memcpy(p->error_msg, ia_buf, (size_t)n + 1);
                    p->error_msg_len = (uint32_t)n;
                }
            }
        }
    }
}

void tv_set_index_oob_error(tv_core* core, const uint32_t* pc,
                            uint64_t idx, uint64_t len) {
    const uint32_t* at = pc ? pc : (core->gc_saved_pc ? core->gc_saved_pc + 1 : NULL);
    int ia_fn = -1; long ia_off = -1;
    if (core->program && at) {
        for (unsigned i = 0; i < core->program->num_functions; i++) {
            tv_loaded_function* fn = &core->program->functions[i];
            if (at > fn->base && at <= fn->base + fn->code_size) {
                ia_fn = (int)i; ia_off = (long)(at - 1 - fn->base); break;
            }
        }
    }
    int have = (len != (uint64_t)-1);
    if (have)
        fprintf(stderr, "typev: index out of bounds (index %llu, length %llu) "
                "(function #%d, pc %ld)\n",
                (unsigned long long)idx, (unsigned long long)len, ia_fn, ia_off);
    else
        fprintf(stderr, "typev: index out of bounds (function #%d, pc %ld)\n",
                ia_fn, ia_off);
    if (core->owner_process) {
        tv_process* p = (tv_process*)core->owner_process;
        p->error_code = TV_ERR_INDEX_OOB;
        if (!p->error_msg) {
            char buf[128];
            int n = have
                ? snprintf(buf, sizeof buf,
                    "index out of bounds (index %llu, length %llu) (function #%d, pc %ld)",
                    (unsigned long long)idx, (unsigned long long)len, ia_fn, ia_off)
                : snprintf(buf, sizeof buf,
                    "index out of bounds (function #%d, pc %ld)", ia_fn, ia_off);
            if (n > 0) {
                p->error_msg = TV_MALLOC((size_t)n + 1);
                if (p->error_msg) {
                    memcpy(p->error_msg, buf, (size_t)n + 1);
                    p->error_msg_len = (uint32_t)n;
                }
            }
        }
    }
}

static void tv_set_array_error(tv_core* core, uint8_t code, const char* what) {
    fprintf(stderr, "typev: %s\n", what);
    if (!core->owner_process) return;
    tv_process* p = (tv_process*)core->owner_process;
    p->error_code = code;
    if (!p->error_msg) {
        size_t n = strlen(what);
        if ((p->error_msg = TV_MALLOC(n + 1)) != NULL) {
            memcpy(p->error_msg, what, n + 1);
            p->error_msg_len = (uint32_t)n;
        }
    }
}

void tv_ffi_fail(tv_core* core, uint8_t code, const char* msg) {
    if (core->io_request_pending == TV_FFI_FAILED) return;
    tv_set_array_error(core, code, msg);
    core->io_request_pending = TV_FFI_FAILED;
}

/* THROW: code 0 is a `throw`; a compiler trap names its own code. */
void tv_op_throw(tv_core* core, void* msg, uint8_t code) {
    tv_string* str = NULL;
    if (msg && (tv_arena_cage_contains(msg) || tv_program_is_literal(core->program, msg)) &&
        (tvgc_hdr_load(msg) & TVGC_TYPE_MASK) == TV_OBJ_STRING)
        str = (tv_string*)msg;
    fputs("typev: uncaught exception", stderr);
    if (str) {
        fputs(": ", stderr);
        fwrite(str->data, 1, str->len, stderr);
    }
    fputc('\n', stderr);
    if (!core->owner_process) return;
    tv_process* p = (tv_process*)core->owner_process;
    p->error_code = code ? code : TV_ERR_THROW;
    if (str) {
        p->error_msg = str;
        p->features |= TV_FEAT_HAS_ERROR_MSG;
    }
}

/* Offset of pc within the running function. core->code is the entry
   function's base, so it is only right at depth zero. */
static long tv_pc_offset(const tv_core* core, const uint32_t* pc) {
    const tv_loaded_program* prog = core->program;
    if (!prog || core->current_func_idx >= prog->num_functions) return -1;
    return (long)(pc - prog->functions[core->current_func_idx].base);
}

void tv_set_grow_error(tv_core* core, const uint32_t* pc, int err) {
    int overflow = (err == TV_ERR_STACK_OVF);
    const char* what = overflow ? "stack overflow" : "out of memory growing the register file";
    int ia_fn = -1; long ia_off = -1;
    if (core->program && pc) {
        for (unsigned i = 0; i < core->program->num_functions; i++) {
            tv_loaded_function* fn = &core->program->functions[i];
            if (pc > fn->base && pc <= fn->base + fn->code_size) {
                ia_fn = (int)i; ia_off = (long)(pc - 1 - fn->base); break;
            }
        }
    }
    fprintf(stderr, "typev: %s (function #%d, pc %ld)\n", what, ia_fn, ia_off);
    if (core->owner_process) {
        tv_process* p = (tv_process*)core->owner_process;
        p->error_code = overflow ? TV_ERR_STACK_OVERFLOW : TV_ERR_GENERIC;
        if (!p->error_msg) {
            char buf[128];
            int n = snprintf(buf, sizeof buf, "%s (function #%d, pc %ld)",
                             what, ia_fn, ia_off);
            if (n > 0) {
                p->error_msg = TV_MALLOC((size_t)n + 1);
                if (p->error_msg) {
                    memcpy(p->error_msg, buf, (size_t)n + 1);
                    p->error_msg_len = (uint32_t)n;
                }
            }
        }
    }
}

/* Returns 1, 0 on pin OOM, -1 for a foreign value. */
int tv_global_publish(tv_core* core, uint16_t d, uint64_t val) {
    if (d < core->n_ptr_globals && val) {
        void* p = (void*)(uintptr_t)val;
        tv_runtime* rt = (tv_runtime*)core->runtime;
        if (rt && rt->shared_G) {
            int owned = tvgc_resolve(core->gc, p) != NULL
                     || (tvgc_in_huge(p)
                         && tvgc_huge_find(&core->gc->huge, p) != NULL);
            if (TV_UNLIKELY(!owned)) {
                /* A program literal lives outside every cage and is permanent:
                 * it needs no pin. Anything else foreign is refused. */
                if (tvgc_in_cage(p) || tvgc_in_huge(p)) return -1;
            } else {
                if (TV_UNLIKELY(!tvgc_note_immortal(core->gc, p))) return 0;
                if (core->owner_process)
                    ((tv_process*)core->owner_process)->features
                        |= TV_FEAT_PUBLISHED_GLOBAL;
            }
        }
        atomic_store_explicit((_Atomic uint64_t*)&core->G[d], val,
                              memory_order_release);
        if (core->gc->state == TVGC_STATE_MARK)
            tvgc_mark_object(core->gc, p);
        return 1;
    }
    atomic_store_explicit((_Atomic uint64_t*)&core->G[d], val,
                          memory_order_relaxed);
    return 1;
}

int tv_core_run(tv_core* core) {
    if (!core || !core->program) return -1;
#ifdef TV_CRASH_TRACE
    { static int _inst = 0; if (!_inst) { _inst = 1; signal(SIGSEGV, tv_crash_handler); signal(SIGABRT, tv_crash_handler); } }
#endif

    tv_loaded_program* prog = core->program;
    if (prog->entry_func_index >= prog->num_functions) {
        fprintf(stderr, "typev: invalid entry function index %u\n",
                prog->entry_func_index);
        return -1;
    }

    if (core->gc) {
        core->gc->core = core;
    }

    tv_reg*    R   = core->base;
    uint32_t*  pc;
    tv_instruction inst;

    tv_regfile* _rf0 = core->active_regfile;
    uint64_t*  NB = _rf0 ? _rf0->null_bits : NULL;
    uint32_t   BI = _rf0 ? (uint32_t)(core->base - _rf0->regs) : 0;
    #define BNT_REFRESH() do { \
        NB = core->active_regfile->null_bits; \
        BI = (uint32_t)(core->base - core->active_regfile->regs); \
        core->bnt_null_bits_cache = NB;  \
    } while(0)
    #define BNT_REFRESH_BI() (BI = (uint32_t)(core->base - core->active_regfile->regs))
    #define NB_GET(slot) (NB[TV_NB_WORD(slot)] &  TV_NB_BIT(slot))
    #define NB_SET(slot) (NB[TV_NB_WORD(slot)] |= TV_NB_BIT(slot))
    #define NB_CLR(slot) (NB[TV_NB_WORD(slot)] &= ~TV_NB_BIT(slot))

#ifdef TV_DEBUG_MAX_REG
    uint8_t _dmr = core->current_max_reg;
    #define ASSERT_WREG(r) do { \
        if (__builtin_expect((uint8_t)(r) > _dmr, 0)) { \
            fprintf(stderr, \
                "MAX_REG VIOLATION: write to r%u exceeds max_reg=%u (pc=%p)\n", \
                (unsigned)(uint8_t)(r), (unsigned)_dmr, (void*)(pc - 1)); \
            abort(); \
        } \
    } while(0)
    #define ASSERT_BNT_NB() do { \
        if (__builtin_expect(NB == NULL, 0)) { \
            fprintf(stderr, \
                "BNT VIOLATION: BNT op dispatched with NB=NULL (pc=%p)\n", \
                (void*)(pc - 1)); \
            abort(); \
        } \
    } while(0)
#else
    #define ASSERT_WREG(r) ((void)0)
    #define ASSERT_BNT_NB() ((void)0)
#endif

    if (core->resume_pc) {
        pc = core->resume_pc;
        core->resume_pc = NULL;
    } else {
        pc = (uint32_t*)core->code;
    }

    if (core->select_resume_ctx) {
        TV_SELECT_COUNT(dbg_select_resume_count);
        tv_select_ctx* sctx = core->select_resume_ctx;
        core->select_resume_ctx = NULL;
        tv_select_token* tok = sctx->token;
        tv_process* this_proc = (tv_process*)core->owner_process;
        int32_t sel_winner = atomic_load(&tok->winner);
        TV_DBG_HOT("[DBG][select] RESUME pid=%u winner=%d tok=%p\n",
                this_proc->pid, sel_winner, (void*)tok);

        if (sel_winner < 0) {
            uint8_t kflags = ps_kill_flags(tv_ps_load(&this_proc->packed_state));
            if (kflags) {
                tv_select_sweep_attempt(sctx, this_proc, tok,
                                        (tv_runtime*)core->runtime);
                tv_ps_set_token(&this_proc->packed_state, 0);
                {
                    int32_t kw = atomic_load(&tok->winner);
                    if (kw >= 0 && kw < (int32_t)sctx->num_cases
                        && !SELECT_IS_SEND_DIR(sctx->cases[kw].is_send)) {
                        tv_select_deliver_pending(tok, this_proc);
                    }
                    tv_select_cleanup_roots(sctx, this_proc, kw);
                }
                tv_select_token_release(tok);
                sctx->armed = 0;
                if (!sctx->cases_inline) TV_FREE(sctx->cases);
                goto select_resume_done;
            }
            fprintf(stderr,
                    "FATAL: select resume: unresolved winner (tok=%p, winner=%d)\n",
                    (void*)tok, sel_winner);
            abort();
        }

        tv_select_sweep_attempt(sctx, this_proc, tok, (tv_runtime*)core->runtime);
        if (sel_winner < (int32_t)sctx->num_cases
            && !SELECT_IS_SEND_DIR(sctx->cases[sel_winner].is_send)) {
            tv_select_deliver_pending(tok, this_proc);
        }

        R[tok->result_reg].i64 = (int64_t)sel_winner;

        tv_select_cleanup_roots(sctx, this_proc, sel_winner);

        tv_ps_set_token(&this_proc->packed_state, 0);

        tv_select_token_release(tok);
        sctx->armed = 0;
        if (!sctx->cases_inline) TV_FREE(sctx->cases);

select_resume_done:;
    }

    if (core->owner_process) {
        tv_process* self = (tv_process*)core->owner_process;
        uint8_t flags = ps_kill_flags(tv_ps_load(&self->packed_state));
        if (flags & TV_KILL_FATAL)
            return tv_kill_exit(self);
    }

    DISPATCH_TABLE;
    DISPATCH_BEGIN();


    TARGET(MOV_RR): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64;
    } NEXT;

    TARGET(MOV_RI): {
        uint8_t a = bc_a(inst);
        int16_t d = (int16_t)bc_d(inst);
        ASSERT_WREG(a);
        R[a].i64 = (int64_t)d;
    } NEXT;

    TARGET(MOV_RK_32): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        ASSERT_WREG(a);
        R[a].u64 = 0;
        R[a].u32 = core->const_base[-(int32_t)d];

    } NEXT;

    TARGET(MOV_RK_64): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        uint32_t lo = core->const_base[-(int32_t)d];
        uint32_t hi = core->const_base[-(int32_t)d - 1];
        ASSERT_WREG(a);
        R[a].u64 = ((uint64_t)hi << 32) | lo;

    } NEXT;

    TARGET(MOV_RG): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        ASSERT_WREG(a);
        R[a].u64 = atomic_load_explicit(
            (_Atomic uint64_t*)&core->G[d],
            d < core->n_ptr_globals ? memory_order_acquire
                                    : memory_order_relaxed);
    } NEXT;

    TARGET(MOV_GR): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        int pub = tv_global_publish(core, d, R[a].u64);
        if (TV_UNLIKELY(pub != 1)) {
            fprintf(stderr, pub == -1
                ? "typev: MOV_GR: a static may only hold objects its writer owns\n"
                : "typev: MOV_GR: out of memory pinning a published global\n");
            if (core->owner_process)
                ((tv_process*)core->owner_process)->error_code =
                    pub == -1 ? TV_ERR_GLOBAL_FOREIGN : TV_ERR_GENERIC;
            return -1;
        }
        if (TV_UNLIKELY(TV_MARKS_ON) && d < core->n_ptr_globals)
            tv_san_publish(core, (void*)R[a].ptr, pc);
    } NEXT;

    TARGET(MOV_RG_N): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        ASSERT_WREG(a);
        R[a].u64 = atomic_load_explicit((_Atomic uint64_t*)&core->G[d], memory_order_relaxed);
        ASSERT_BNT_NB();
        if (__builtin_expect(NB != NULL, 1)) {
            if (atomic_load_explicit((_Atomic uint64_t*)&core->G[d + 1], memory_order_relaxed)) {
                NB_CLR(BI + a);
            } else {
                NB_SET(BI + a);
            }
        }
    } NEXT;

    TARGET(MOV_GR_N): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        ASSERT_BNT_NB();
        atomic_store_explicit((_Atomic uint64_t*)&core->G[d], R[a].u64, memory_order_relaxed);
        atomic_store_explicit((_Atomic uint64_t*)&core->G[d + 1],
                              (NB && NB_GET(BI + a)) ? 0 : 1, memory_order_relaxed);
    } NEXT;

    TARGET(UOBJ_EQ): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_uobj* ub = (tv_uobj*)R[b].ptr;
        tv_uobj* uc = (tv_uobj*)R[c].ptr;
        ASSERT_WREG(a);
        R[a].u64 = (ub && uc) ? (ub->ptr == uc->ptr) : (ub == uc);
    } NEXT;

    TARGET(MOV_ZERO): {
        uint8_t a = bc_a(inst);
        ASSERT_WREG(a);
        R[a].ptr = 0;
    } NEXT;


    TARGET(ADD_IU_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 + R[c].u64;
    } NEXT;

    TARGET(ADD_IU_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 + (uint64_t)(int64_t)c;
    } NEXT;

    TARGET(SUB_IU_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 - R[c].u64;
    } NEXT;

    TARGET(SUB_IU_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 - (uint64_t)(int64_t)c;
    } NEXT;

    TARGET(MUL_IU_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 * R[c].u64;
    } NEXT;

    TARGET(MUL_IU_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 * (uint64_t)(int64_t)c;
    } NEXT;

    TARGET(DIV_I_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        if (R[c].i64 == 0) {
            fprintf(stderr, "typev: division by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].i64 = (R[c].i64 == -1) ? (int64_t)(0 - (uint64_t)R[b].i64)
                                    : R[b].i64 / R[c].i64;
    } NEXT;

    TARGET(DIV_U_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        if (R[c].u64 == 0) {
            fprintf(stderr, "typev: division by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 / R[c].u64;
    } NEXT;

    TARGET(DIV_I_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        if (c == 0) {
            fprintf(stderr, "typev: division by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].i64 = (c == -1) ? (int64_t)(0 - (uint64_t)R[b].i64)
                             : R[b].i64 / (int64_t)c;
    } NEXT;

    TARGET(DIV_U_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        uint8_t c = bc_c(inst);
        if (c == 0) {
            fprintf(stderr, "typev: division by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 / (uint64_t)c;
    } NEXT;

    TARGET(MOD_I_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        if (R[c].i64 == 0) {
            fprintf(stderr, "typev: modulo by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].i64 = (R[c].i64 == -1) ? 0 : R[b].i64 % R[c].i64;
    } NEXT;

    TARGET(MOD_U_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        if (R[c].u64 == 0) {
            fprintf(stderr, "typev: modulo by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 % R[c].u64;
    } NEXT;

    TARGET(MOD_F_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = fmodf(R[b].f32, R[c].f32);
    } NEXT;

    TARGET(MOD_D_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = fmod(R[b].f64, R[c].f64);
    } NEXT;

    TARGET(MOD_I_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        if (c == 0) {
            fprintf(stderr, "typev: modulo by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].i64 = (c == -1) ? 0 : R[b].i64 % (int64_t)c;
    } NEXT;

    TARGET(MOD_U_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        uint8_t c = bc_c(inst);
        if (c == 0) {
            fprintf(stderr, "typev: modulo by zero\n");
            if (core->owner_process) ((tv_process*)core->owner_process)->error_code = TV_ERR_DIV_BY_ZERO;
            return -1;
        }
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 % (uint64_t)c;
    } NEXT;

    TARGET(MOD_F_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = fmodf(R[b].f32, (float)c);
    } NEXT;

    TARGET(MOD_D_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = fmod(R[b].f64, (double)c);
    } NEXT;

    TARGET(NEG_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        ASSERT_WREG(a);
        R[a].u64 = 0u - R[b].u64;
    } NEXT;


    TARGET(ADD_F_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 + R[c].f32;
    } NEXT;

    TARGET(ADD_F_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 + (float)c;
    } NEXT;

    TARGET(SUB_F_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 - R[c].f32;
    } NEXT;

    TARGET(SUB_F_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 - (float)c;
    } NEXT;

    TARGET(MUL_F_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 * R[c].f32;
    } NEXT;

    TARGET(MUL_F_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 * (float)c;
    } NEXT;

    TARGET(DIV_F_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 / R[c].f32;
    } NEXT;

    TARGET(DIV_F_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f32 = R[b].f32 / (float)c;
    } NEXT;

    TARGET(NEG_F): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        ASSERT_WREG(a);
        R[a].f32 = -R[b].f32;
    } NEXT;


    TARGET(ADD_D_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 + R[c].f64;
    } NEXT;

    TARGET(ADD_D_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 + (double)c;
    } NEXT;

    TARGET(SUB_D_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 - R[c].f64;
    } NEXT;

    TARGET(SUB_D_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 - (double)c;
    } NEXT;

    TARGET(MUL_D_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 * R[c].f64;
    } NEXT;

    TARGET(MUL_D_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 * (double)c;
    } NEXT;

    TARGET(DIV_D_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 / R[c].f64;
    } NEXT;

    TARGET(DIV_D_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].f64 = R[b].f64 / (double)c;
    } NEXT;

    TARGET(NEG_D): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        ASSERT_WREG(a);
        R[a].f64 = -R[b].f64;
    } NEXT;


    TARGET(LT_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].i64 < R[b].i64) pc++;
    } NEXT;

    TARGET(LT_U): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].u64 < R[b].u64) pc++;
    } NEXT;

    TARGET(LT_F): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f32 < R[b].f32) pc++;
    } NEXT;

    TARGET(LT_D): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f64 < R[b].f64) pc++;
    } NEXT;

    TARGET(GE_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].i64 >= R[b].i64) pc++;
    } NEXT;

    TARGET(GE_U): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].u64 >= R[b].u64) pc++;
    } NEXT;

    TARGET(GE_F): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f32 >= R[b].f32) pc++;
    } NEXT;

    TARGET(GE_D): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f64 >= R[b].f64) pc++;
    } NEXT;

    TARGET(LE_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].i64 <= R[b].i64) pc++;
    } NEXT;

    TARGET(LE_U): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].u64 <= R[b].u64) pc++;
    } NEXT;

    TARGET(LE_F): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f32 <= R[b].f32) pc++;
    } NEXT;

    TARGET(LE_D): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f64 <= R[b].f64) pc++;
    } NEXT;

    TARGET(GT_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].i64 > R[b].i64) pc++;
    } NEXT;

    TARGET(GT_U): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].u64 > R[b].u64) pc++;
    } NEXT;

    TARGET(GT_F): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f32 > R[b].f32) pc++;
    } NEXT;

    TARGET(GT_D): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f64 > R[b].f64) pc++;
    } NEXT;

    TARGET(EQ_IU): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].u64 == R[b].u64) pc++;
    } NEXT;

    TARGET(EQ_F): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f32 == R[b].f32) pc++;
    } NEXT;

    TARGET(EQ_D): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f64 == R[b].f64) pc++;
    } NEXT;

    TARGET(NE_IU): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].u64 != R[b].u64) pc++;
    } NEXT;

    TARGET(NE_F): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f32 != R[b].f32) pc++;
    } NEXT;

    TARGET(NE_D): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[a].f64 != R[b].f64) pc++;
    } NEXT;

    TARGET(EQ_S): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_string* sa = (tv_string*)R[a].ptr;
        tv_string* sb = (tv_string*)R[b].ptr;
        if (sa && sb && sa->len == sb->len &&
            (sa->len == 0 || memcmp(sa->data, sb->data, sa->len) == 0)) {
            pc++;
        }
    } NEXT;

    TARGET(NE_S): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_string* sa = (tv_string*)R[a].ptr;
        tv_string* sb = (tv_string*)R[b].ptr;
        int equal = (sa && sb && sa->len == sb->len &&
                    (sa->len == 0 || memcmp(sa->data, sb->data, sa->len) == 0));
        if (!equal) pc++;
    } NEXT;

    TARGET(ISTRUE): {
        uint8_t a = bc_a(inst);
        if (R[a].u64 != 0) pc++;
    } NEXT;

    TARGET(ISFALSE): {
        uint8_t a = bc_a(inst);
        if (R[a].u64 == 0) pc++;
    } NEXT;

    TARGET(ISTC): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (R[b].u64) { R[a].u64 = R[b].u64; pc++; }
    } NEXT;

    TARGET(ISFC): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (!R[b].u64) { R[a].u64 = R[b].u64; pc++; }
    } NEXT;


    TARGET(LT_I_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].i64 < (int64_t)c) pc++;
    } NEXT;

    TARGET(LT_U_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].u64 < (uint64_t)(int64_t)c) pc++;
    } NEXT;

    TARGET(GE_I_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].i64 >= (int64_t)c) pc++;
    } NEXT;

    TARGET(GE_U_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].u64 >= (uint64_t)(int64_t)c) pc++;
    } NEXT;

    TARGET(LE_I_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].i64 <= (int64_t)c) pc++;
    } NEXT;

    TARGET(LE_U_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].u64 <= (uint64_t)(int64_t)c) pc++;
    } NEXT;

    TARGET(GT_I_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].i64 > (int64_t)c) pc++;
    } NEXT;

    TARGET(GT_U_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].u64 > (uint64_t)(int64_t)c) pc++;
    } NEXT;

    TARGET(EQ_IU_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].u64 == (uint64_t)(int64_t)c) pc++;
    } NEXT;

    TARGET(NE_IU_RI): {
        uint8_t a = bc_a(inst); int8_t c = (int8_t)bc_c(inst);
        if (R[a].u64 != (uint64_t)(int64_t)c) pc++;
    } NEXT;


    TARGET(NOT): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 ? 0 : 1;
    } NEXT;

    TARGET(AND_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = (R[b].u64 && R[c].u64) ? 1 : 0;
    } NEXT;

    TARGET(OR_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = (R[b].u64 || R[c].u64) ? 1 : 0;
    } NEXT;


    TARGET(BAND_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 & R[c].u64;
    } NEXT;

    TARGET(BOR_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 | R[c].u64;
    } NEXT;

    TARGET(BXOR_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 ^ R[c].u64;
    } NEXT;

    TARGET(BAND_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 & (uint64_t)(int64_t)c;
    } NEXT;

    TARGET(BAND_RK): {
        uint8_t a = bc_a(inst);
        uint16_t d = bc_d(inst);
        R[a].u64 &= (uint64_t)core->const_base[-(int32_t)d];
    } NEXT;

    TARGET(BOR_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 | (uint64_t)(int64_t)c;
    } NEXT;

    TARGET(BOR_RK): {
        uint8_t a = bc_a(inst);
        uint16_t d = bc_d(inst);
        R[a].u64 |= (uint64_t)core->const_base[-(int32_t)d];
    } NEXT;

    TARGET(BXOR_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        int8_t c = (int8_t)bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 ^ (uint64_t)(int64_t)c;
    } NEXT;

    TARGET(BXOR_RK): {
        uint8_t a = bc_a(inst);
        uint16_t d = bc_d(inst);
        R[a].u64 ^= (uint64_t)core->const_base[-(int32_t)d];
    } NEXT;

    TARGET(BNOT): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        ASSERT_WREG(a);
        R[a].u64 = ~R[b].u64;
    } NEXT;

    TARGET(SHL_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 << (R[c].u64 & 63);
    } NEXT;

    TARGET(SHR_I_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].i64 = R[b].i64 >> (R[c].u64 & 63);
    } NEXT;

    TARGET(SHR_U_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 >> (R[c].u64 & 63);
    } NEXT;

    TARGET(SHL_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 << (c & 63);
    } NEXT;

    TARGET(SHR_I_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].i64 = R[b].i64 >> (c & 63);
    } NEXT;

    TARGET(SHR_U_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(a);
        R[a].u64 = R[b].u64 >> (c & 63);
    } NEXT;


    TARGET(CAST): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        switch (c) {
            case 0:  R[a].i64 = tv_cast_f64_i64((double)R[b].f32); break;
            case 1:  R[a].f32 = (float)R[b].i64;      break;
            case 2:  R[a].u64 = tv_cast_f64_u64((double)R[b].f32); break;
            case 3:  R[a].f32 = (float)R[b].u64;      break;
            case 4:  R[a].i64 = tv_cast_f64_i64(R[b].f64); break;
            case 5:  R[a].f64 = (double)R[b].i64;     break;
            case 6:  R[a].u64 = tv_cast_f64_u64(R[b].f64); break;
            case 7:  R[a].f64 = (double)R[b].u64;     break;
            case 8:  R[a].u64 = (uint64_t)R[b].i64;   break;
            case 9:  R[a].i64 = (int64_t)R[b].u64;    break;
            case 10: R[a].f64 = (double)R[b].f32;     break;
            case 11: R[a].f32 = (float)R[b].f64;      break;
            default: goto L_CORRUPTION;
        }
    } NEXT;


    TARGET(JMP): {
        int16_t offset = (int16_t)(bc_d(inst) - BCBIAS_J);
        pc += offset;
        if (offset < 0) {
            if (__builtin_expect(--core->safepoint_counter <= 0, 0)) {
                int action = tv_safepoint_slow(core);
                if (__builtin_expect(action == TV_PREEMPT, 0)) {
                    core->resume_pc = pc;
                    return TV_PREEMPT;
                }
                if (action == TV_RUN_ERROR) return TV_RUN_ERROR;
            }
        }
    } NEXT;

    TARGET(FORII): {
        uint8_t  a = bc_a(inst);
        int16_t  offset = (int16_t)(bc_d(inst) - BCBIAS_J);
        if (!(R[a].i64 < R[a + 1].i64)) {
            pc += offset;
        }
    } NEXT;

    TARGET(FORIU): {
        uint8_t  a = bc_a(inst);
        int16_t  offset = (int16_t)(bc_d(inst) - BCBIAS_J);
        if (!(R[a].u64 < R[a + 1].u64)) {
            pc += offset;
        }
    } NEXT;

    TARGET(FORLI): {
        uint8_t  a = bc_a(inst);
        int16_t  offset = (int16_t)(bc_d(inst) - BCBIAS_J);
        R[a].u64 += R[a + 2].u64;
        if (R[a].i64 < R[a + 1].i64) {
            pc += offset;
            if (__builtin_expect(--core->safepoint_counter <= 0, 0)) {
                int action = tv_safepoint_slow(core);
                if (__builtin_expect(action == TV_PREEMPT, 0)) {
                    core->resume_pc = pc;
                    return TV_PREEMPT;
                }
                if (action == TV_RUN_ERROR) return TV_RUN_ERROR;
            }
        }
    } NEXT;

    TARGET(FORLU): {
        uint8_t  a = bc_a(inst);
        int16_t  offset = (int16_t)(bc_d(inst) - BCBIAS_J);
        R[a].u64 += R[a + 2].u64;
        if (R[a].u64 < R[a + 1].u64) {
            pc += offset;
            if (__builtin_expect(--core->safepoint_counter <= 0, 0)) {
                int action = tv_safepoint_slow(core);
                if (__builtin_expect(action == TV_PREEMPT, 0)) {
                    core->resume_pc = pc;
                    return TV_PREEMPT;
                }
                if (action == TV_RUN_ERROR) return TV_RUN_ERROR;
            }
        }
    } NEXT;


    TARGET(CORO_GET_RET_R): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_coroutine* coro = core->activeCoroutine;
        if (__builtin_expect(b > coro->current_max_reg, 0)) return TV_RUN_ERROR;
        uint8_t slot = (uint8_t)(coro->current_max_reg - b);
        ASSERT_WREG(a);
        R[a].u64 = coro->regfile.regs[slot].u64;
    } NEXT;


    TARGET(STRUCT_ALLOC_I): {
        core->gc_saved_pc = pc - 1;
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        uint32_t shape_id = core->const_base[-(int32_t)d];
        tv_struct* s = (tv_struct*)tv_op_struct_alloc(core, shape_id);
        if (!s) { fprintf(stderr, "typev: STRUCT_ALLOC_I out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)s;
    } NEXT;

    TARGET(STRUCT_ALLOC_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint32_t shape_id = (uint32_t)R[b].u64;
        tv_struct* s = (tv_struct*)tv_op_struct_alloc(core, shape_id);
        if (!s) { fprintf(stderr, "typev: STRUCT_ALLOC_R out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)s;
    } NEXT;

    TARGET(STRUCT_GET_R): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        R[a].u64 = s->data[R[c].u64];
    } NEXT;

    TARGET(STRUCT_GET_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        R[a].u64 = s->data[c];
    } NEXT;

    TARGET(STRUCT_SET_R): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        TV_SAN_WRITE(s, "a struct field");
        s->data[R[c].u64] = R[a].u64;
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect(s->ptrbm && ((s->ptrbm[R[c].u64 >> 3] >> (R[c].u64 & 7)) & 1), 0)) {
            fprintf(stderr, "CONTRACT VIOLATION: STRUCT_SET_R on ptrbm field (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
    } NEXT;

    TARGET(STRUCT_SET_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        TV_SAN_WRITE(s, "a struct field");
        s->data[c] = R[a].u64;
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect(s->ptrbm && ((s->ptrbm[c >> 3] >> (c & 7)) & 1), 0)) {
            fprintf(stderr, "CONTRACT VIOLATION: STRUCT_SET_I on ptrbm field (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
    } NEXT;


    TARGET(CLASS_ALLOC): {
        core->gc_saved_pc = pc - 1;
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        uint32_t shape_id = core->const_base[-(int32_t)d];
        tv_class* cls = (tv_class*)tv_op_class_alloc(core, shape_id);
        if (!cls) { fprintf(stderr, "typev: CLASS_ALLOC out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)cls;
    } NEXT;

    TARGET(CLASS_GET_R): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        uint8_t fid = (uint8_t)R[c].u64;
        if (fid < cls->nfields) { memcpy(&R[a].u64, cls->data + cls->foffset[fid], 8); }
        else { R[a].u64 = 0; }

    } NEXT;

    TARGET(CLASS_GET_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        if (c >= cls->nfields) { fprintf(stderr, "typev: CLASS_GET_I field index %u out of bounds (%u fields)\n", c, cls->nfields); return -1; }
        memcpy(&R[a].u64, cls->data + cls->foffset[c], 8);
    } NEXT;

    TARGET(CLASS_SET_R): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        uint8_t fid = (uint8_t)R[c].u64;
        if (fid < cls->nfields) {
            TV_SAN_WRITE(cls, "a class field");
            if ((cls->ptrbm[fid / 64] >> (fid % 64)) & 1)
                TV_REF_STORE(cls, cls->data + cls->foffset[fid], R[a].u64, memcpy(cls->data + cls->foffset[fid], &R[a].u64, 8));
            else
                memcpy(cls->data + cls->foffset[fid], &R[a].u64, 8);
        }
    } NEXT;

    TARGET(CLASS_SET_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        if (c >= cls->nfields) { fprintf(stderr, "typev: CLASS_SET_I field index %u out of bounds (%u fields)\n", c, cls->nfields); return -1; }
        TV_SAN_WRITE(cls, "a class field");
        if ((cls->ptrbm[c / 64] >> (c % 64)) & 1)
            TV_REF_STORE(cls, cls->data + cls->foffset[c], R[a].u64, memcpy(cls->data + cls->foffset[c], &R[a].u64, 8));
        else
            memcpy(cls->data + cls->foffset[c], &R[a].u64, 8);
    } NEXT;

    TARGET(CLASS_GET_METHOD_R): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        uint16_t slot = (uint16_t)R[c].u64;
        if (slot < cls->nmethods) {
            ASSERT_WREG(a);
            R[a].u64 = (uint64_t)cls->gmethods[slot];
        } else {
            R[a].u64 = 0;
        }
    } NEXT;

    TARGET(CLASS_GET_METHOD_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        uint16_t slot = (uint16_t)c;
        if (slot < cls->nmethods) {
            ASSERT_WREG(a);
            R[a].u64 = (uint64_t)cls->gmethods[slot];
        } else {
            R[a].u64 = 0;
        }
    } NEXT;

    TARGET(OP_INTERFACE_IS_C_I): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        if (R[a].ptr != 0) {
            uint8_t t = tvgc_hdr_load((void*)R[a].ptr) & TVGC_TYPE_MASK;
            if (t == TV_OBJ_CLASS || t == TV_OBJ_CLASS_PTR) {
                tv_class* cls = (tv_class*)R[a].ptr;
                if (cls->uid == (uint32_t)d) pc++;
            }
        }
    } NEXT;

    TARGET(OP_I_HAS_M_I): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        if (R[a].ptr != 0) {
            uint8_t t = tvgc_hdr_load((void*)R[a].ptr) & TVGC_TYPE_MASK;
            if (t == TV_OBJ_CLASS || t == TV_OBJ_CLASS_PTR) {
                tv_class* cls = (tv_class*)R[a].ptr;
                if (cls->method_name_bm != NULL) {
                    uint16_t word_idx = d / 64;
                    uint16_t bit_idx  = d % 64;
                    if (word_idx < cls->method_name_bm_size) {
                        if (cls->method_name_bm[word_idx] & (1ULL << bit_idx))
                            pc++;
                    }
                }
            }
        }
    } NEXT;


    TARGET(ARRAY_ALLOC): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        uint64_t len = R[b].u64;
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect(((c >> 7) & 1) && (c & 1), 0)) {
            fprintf(stderr, "BNT VIOLATION: ARRAY_ALLOC with nullable && isptr (pc=%p)\n",
                    (void*)(pc - 1));
            abort();
        }
#endif
        tv_array* arr = (tv_array*)tv_op_array_alloc(core, len, c);
        if (!arr) { fprintf(stderr, "typev: ARRAY_ALLOC out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)arr;
    } NEXT;

    TARGET(ARRAY_LENGTH): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        ASSERT_WREG(a);
        R[a].u64 = arr->len;

    } NEXT;

    TARGET(ARRAY_EXTEND_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (TV_UNLIKELY(!R[a].ptr)) goto L_illegal_access;
        TV_SAN_WRITE(R[a].ptr, "an array (resize)");
        if (tv_asm_arr_extend(core, &R[a].u64, R[b].u64) != 0) {
            fprintf(stderr, "typev: ARRAY_EXTEND out of memory\n"); return -1;
        }
    } NEXT;

    TARGET(ARRAY_EXTEND_I): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (TV_UNLIKELY(!R[a].ptr)) goto L_illegal_access;
        TV_SAN_WRITE(R[a].ptr, "an array (resize)");
        if (tv_asm_arr_extend(core, &R[a].u64, (uint64_t)b) != 0) {
            fprintf(stderr, "typev: ARRAY_EXTEND out of memory\n"); return -1;
        }
    } NEXT;

    TARGET(ARRAY_EXTEND_V): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        if (!R[a].ptr) {
            fprintf(stderr, "typev: ARRAY_EXTEND_V null array at pc=%ld\n",
                    tv_pc_offset(core, pc) - 1);
            return -1;
        }
        TV_SAN_WRITE(R[a].ptr, "an array (resize)");
        if (tv_asm_arr_extend_v(core, &R[a].u64, R[b].u64, R[c]) != 0) {
            fprintf(stderr, "typev: ARRAY_EXTEND_V failed (out of memory?)\n");
            return -1;
        }
    } NEXT;

    TARGET(ARRAY_SLICE): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* src = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!src)) goto L_illegal_access;
        uint64_t start = R[c].u64;
        uint64_t end = R[c + 1].u64;
        tv_array* arr = (tv_array*)tv_op_array_slice(core, src, start, end);
        if (!arr) { fprintf(stderr, "typev: ARRAY_SLICE out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)arr;
    } NEXT;

    TARGET(ARRAY_EXTEND_FROM): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* dest = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!dest)) goto L_illegal_access;
        tv_array* src = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!src)) goto L_illegal_access;
        uint64_t start = R[c].u64;
        if (src->len > 0 &&
            (start > dest->len || src->len > dest->len - start)) {
            fprintf(stderr, "typev: ARRAY_EXTEND_FROM out of bounds: start=%lu src_len=%lu dest_len=%lu\n",
                    (unsigned long)start, (unsigned long)src->len, (unsigned long)dest->len);
            return -1;
        }
        TV_SAN_WRITE(dest, "an array (copyFrom)");
        if (TV_UNLIKELY(tvgc_hdr_load(dest) & TVGC_SHARED_BIT) && dest->isptr && src->len > 0) tv_guard_shape(core, dest, "an array (copyFrom)", pc);
        (void)tv_op_array_extend_from(core, dest, src, start);
    } NEXT;

    TARGET(ARRAY_GET_N_R): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        ARR_BOUNDS(arr, R[c].u64);
        ARR_LOAD(R[a], arr->data, R[c].u64, arr->esize);
    } NEXT;

    TARGET(ARRAY_GET_N_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        ARR_BOUNDS(arr, c);
        ARR_LOAD(R[a], arr->data, c, arr->esize);
    } NEXT;

    TARGET(ARRAY_SET_N_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        ARR_BOUNDS(arr, R[b].u64);
        TV_SAN_WRITE(arr, "an array element");
        ARR_STORE(arr->data, R[b].u64, R[c], arr->esize);
    } NEXT;

    TARGET(ARRAY_SET_N_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        ARR_BOUNDS(arr, b);
        TV_SAN_WRITE(arr, "an array element");
        ARR_STORE(arr->data, b, R[c], arr->esize);
    } NEXT;

    TARGET(ARRAY_SET_RK): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = core->const_base[-(int32_t)b];
        if (idx < arr->len) {
            TV_SAN_WRITE(arr, "an array element");
            if (arr->isptr) TV_REF_STORE(arr, arr->data + idx * arr->esize, R[c].u64, ARR_STORE(arr->data, idx, R[c], arr->esize));
            else ARR_STORE(arr->data, idx, R[c], arr->esize);
        }
        else { tv_set_index_oob_error(core, pc, idx, arr->len); return -1; }
    } NEXT;

    TARGET(ARRAY_SET_IR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = R[b].u64;
        if (idx < arr->len) {
            TV_SAN_WRITE(arr, "an array element");
            ARR_STORE_IMM(arr->data, idx, c, arr->esize);
        }
        else { tv_set_index_oob_error(core, pc, idx, arr->len); return -1; }
    } NEXT;

    TARGET(ARRAY_SET_II): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        if (b < arr->len) {
            TV_SAN_WRITE(arr, "an array element");
            ARR_STORE_IMM(arr->data, (uint64_t)b, c, arr->esize);
        }
        else { tv_set_index_oob_error(core, pc, (uint64_t)b, arr->len); return -1; }
    } NEXT;

    TARGET(ARRAY_SET_IK): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = core->const_base[-(int32_t)b];
        if (idx < arr->len) {
            TV_SAN_WRITE(arr, "an array element");
            ARR_STORE_IMM(arr->data, idx, c, arr->esize);
        }
        else { tv_set_index_oob_error(core, pc, idx, arr->len); return -1; }
    } NEXT;


    TARGET(ARRAY_PUSH): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        TV_SAN_WRITE(arr, "an array (push)");
        uint8_t esize = arr->esize;
        uint64_t len = arr->len;
        uint64_t cap = arr->cap;
        if (TV_UNLIKELY(len >= cap) && (tvgc_hdr_load(arr) & TVGC_SHARED_BIT)) {
            if (tv_guard_num_quick(core, arr, 1, R[b].u64, NULL) || tv_guard_push(core, arr, R[b].u64, pc)) NEXT;      /* made in place: the array stays frozen */
            cap = arr->cap;                                         /* read by nobody any more: it has its room back */
        }
        if (__builtin_expect(len >= cap, 0)) {
            uint64_t new_cap = cap ? cap * 2 : 8;
            size_t new_size = new_cap * esize;
            int was_embedded = tv_array_data_is_embedded(arr);
            uint8_t* new_data = (uint8_t*)tv_arr_data_alloc(core->gc, new_size);
            if (!new_data) { fprintf(stderr, "typev: ARRAY_PUSH out of memory\n"); return -1; }
            uint8_t* new_nullbm = NULL;
            if (arr->ext_flags & TV_ARRAY_EXT_NULLABLE) {
                new_nullbm = TV_CALLOC(1, TV_ARR_NB_BYTES(new_cap));
                if (!new_nullbm) {
                    tv_arr_data_free(core->gc, new_data, new_size);
                    fprintf(stderr, "typev: ARRAY_PUSH nullbm out of memory\n"); return -1;
                }
                if (arr->nullbm)
                    memcpy(new_nullbm, arr->nullbm, TV_ARR_NB_BYTES(cap));
            }
            if (arr->data && len > 0)
                memcpy(new_data, arr->data, len * esize);
            if ((was_embedded || arr->data == NULL) &&
                TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr))) {
                tv_arr_data_free(core->gc, new_data, new_size);
                TV_FREE(new_nullbm);
                fprintf(stderr, "typev: ARRAY_PUSH finalizer out of memory\n");
                return -1;
            }
            if (arr->data && !was_embedded)
                tv_array_data_release(core->gc, arr);
            if (arr->nullbm && !was_embedded)
                TV_FREE(arr->nullbm);
            arr->data = new_data;
            arr->cap = new_cap;
            if (new_nullbm) arr->nullbm = new_nullbm;
        }
        if (arr->isptr) {
            TV_REF_STORE(arr, arr->data + len * esize, R[b].u64, (memcpy(arr->data + len * esize, &R[b], esize), arr->len = len + 1));
        } else {
            memcpy(arr->data + len * esize, &R[b], esize);
            arr->len = len + 1;
        }
        if (arr->nullbm) {
            tv_regfile* rf = core->active_regfile;
            if (rf->null_bits && TV_NB_GET(rf, BI + b)) {
                TV_ARR_NB_SET(arr, len);
            } else {
                TV_ARR_NB_CLR(arr, len);
            }
        }
    } NEXT;

    TARGET(ARRAY_POP): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        if (__builtin_expect(arr->len == 0, 0)) {
            tv_set_array_error(core, TV_ERR_ARRAY_POP, "pop from an empty array");
            return -1;
        }
        TV_SAN_WRITE(arr, "an array (pop)");
        if (TV_UNLIKELY(tvgc_hdr_load(arr) & TVGC_SHARED_BIT)) {
            if (tv_guard_num_quick(core, arr, 0, 0, &R[a].u64) || tv_guard_pop(core, arr, &R[a].u64)) NEXT;      /* made in place: the array stays frozen */
            tv_guard_shape(core, arr, "an array (pop)", pc);
        }
        arr->len--;
        uint8_t esize = arr->esize;
        R[a].u64 = 0;
        memcpy(&R[a], arr->data + arr->len * esize, esize);
        memset(arr->data + arr->len * esize, 0, esize);
        if (arr->nullbm) {
            tv_regfile* rf = core->active_regfile;
            if (rf->null_bits) {
                uint32_t abs_a = BI + a;
                if (TV_ARR_NB_GET(arr, arr->len)) {
                    TV_NB_SET(rf, abs_a);
                } else {
                    TV_NB_CLR(rf, abs_a);
                }
            }
            TV_ARR_NB_CLR(arr, arr->len);
        }
    } NEXT;

    TARGET(ARRAY_INSERT): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = R[b].u64;
        uint8_t esize = arr->esize;
        uint64_t len = arr->len;
        uint64_t cap = arr->cap;
        if (__builtin_expect(idx > len, 0)) {
            tv_set_array_error(core, TV_ERR_ARRAY_INSERT, "insert past the end of an array");
            return -1;
        }
        TV_SAN_WRITE(arr, "an array (insert)");
        if (TV_UNLIKELY(tvgc_hdr_load(arr) & TVGC_SHARED_BIT)) { tv_guard_shape(core, arr, "an array (insert)", pc); cap = arr->cap; }
        if (__builtin_expect(len >= cap, 0)) {
            uint64_t new_cap = cap ? cap * 2 : 8;
            size_t new_size = new_cap * esize;
            int was_embedded = tv_array_data_is_embedded(arr);
            uint8_t* new_data = (uint8_t*)tv_arr_data_alloc(core->gc, new_size);
            if (!new_data) { fprintf(stderr, "typev: ARRAY_INSERT out of memory\n"); return -1; }
            uint8_t* new_nullbm = NULL;
            if (arr->ext_flags & TV_ARRAY_EXT_NULLABLE) {
                new_nullbm = TV_CALLOC(1, TV_ARR_NB_BYTES(new_cap));
                if (!new_nullbm) {
                    tv_arr_data_free(core->gc, new_data, new_size);
                    fprintf(stderr, "typev: ARRAY_INSERT nullbm out of memory\n"); return -1;
                }
                if (arr->nullbm)
                    memcpy(new_nullbm, arr->nullbm, TV_ARR_NB_BYTES(cap));
                if (len > 0)
                    tv_arr_nb_shift_right(new_nullbm, idx, len);
            }
            if (arr->data && idx > 0)
                memcpy(new_data, arr->data, idx * esize);
            if (arr->data && idx < len)
                memcpy(new_data + (idx + 1) * esize,
                       arr->data + idx * esize, (len - idx) * esize);
            if ((was_embedded || arr->data == NULL) &&
                TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr))) {
                tv_arr_data_free(core->gc, new_data, new_size);
                TV_FREE(new_nullbm);
                fprintf(stderr, "typev: ARRAY_INSERT finalizer out of memory\n");
                return -1;
            }
            if (arr->data && !was_embedded)
                tv_array_data_release(core->gc, arr);
            if (arr->nullbm && !was_embedded)
                TV_FREE(arr->nullbm);
            arr->data = new_data;
            arr->cap = new_cap;
            if (new_nullbm) arr->nullbm = new_nullbm;
        } else {
            if (idx < len) {
                memmove(arr->data + (idx + 1) * esize,
                        arr->data + idx * esize,
                        (len - idx) * esize);
            }
            if (arr->nullbm && len > 0) {
                tv_arr_nb_shift_right(arr->nullbm, idx, len);
            }
        }
        memcpy(arr->data + idx * esize, &R[c], esize);
        arr->len = len + 1;
        if (arr->isptr) tv_gc_write_barrier_ptr(core->gc, arr, (void*)R[c].ptr);
        if (arr->nullbm) {
            tv_regfile* rf = core->active_regfile;
            if (rf->null_bits && TV_NB_GET(rf, BI + c)) {
                TV_ARR_NB_SET(arr, idx);
            } else {
                TV_ARR_NB_CLR(arr, idx);
            }
        }
    } NEXT;

    TARGET(ARRAY_REMOVE): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = R[c].u64;
        uint8_t esize = arr->esize;
        uint64_t old_len = arr->len;
        if (__builtin_expect(idx >= old_len, 0)) {
            fprintf(stderr, "typev: ARRAY_REMOVE index out of bounds: idx=%lu len=%lu\n",
                    (unsigned long)idx, (unsigned long)old_len); return -1;
        }
        TV_SAN_WRITE(arr, "an array (remove)");
        if (TV_UNLIKELY(tvgc_hdr_load(arr) & TVGC_SHARED_BIT)) tv_guard_shape(core, arr, "an array (remove)", pc);
        ASSERT_WREG(a);
        R[a].u64 = 0;
        memcpy(&R[a], arr->data + idx * esize, esize);
        if (arr->nullbm) {
            tv_regfile* rf = core->active_regfile;
            if (rf->null_bits) {
                uint32_t abs_a = BI + a;
                if (TV_ARR_NB_GET(arr, idx)) {
                    TV_NB_SET(rf, abs_a);
                } else {
                    TV_NB_CLR(rf, abs_a);
                }
            }
        }
        arr->len = old_len - 1;
        if (idx < arr->len) {
            memmove(arr->data + idx * esize,
                    arr->data + (idx + 1) * esize,
                    (arr->len - idx) * esize);
        }
        memset(arr->data + arr->len * esize, 0, esize);
        if (arr->nullbm) {
            tv_arr_nb_shift_left(arr->nullbm, idx, old_len);
        }
    } NEXT;

    TARGET(ARRAY_CONCAT): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr1 = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr1)) goto L_illegal_access;
        tv_array* arr2 = (tv_array*)R[c].ptr;
        if (TV_UNLIKELY(!arr2)) goto L_illegal_access;
        uint64_t new_len = arr1->len + arr2->len;
        uint8_t esize = arr1->esize;
        int arr_type = tvgc_hdr_load(arr1) & TVGC_TYPE_MASK;
        size_t data_size = new_len * esize;
        int result_nullable = (arr1->ext_flags | arr2->ext_flags) & TV_ARRAY_EXT_NULLABLE;
        size_t nullbm_bytes = result_nullable ? TV_ARR_NB_BYTES(new_len) : 0;
        size_t total = sizeof(tv_array) + data_size + nullbm_bytes;
        int embed = (data_size > 0 && data_size <= TV_ARRAY_EMBED_MAX_DATA
                     && total <= tv_gc_max_arena_alloc(core->gc));
        tv_array* result = (tv_array*)tv_gc_alloc(core->gc,
                               embed ? total : sizeof(tv_array), arr_type);
        if (!result) { fprintf(stderr, "typev: ARRAY_CONCAT out of memory\n"); return -1; }
        result->header.type = arr_type;
        result->len = new_len;
        result->cap = new_len;
        result->esize = esize;
        result->isptr = arr1->isptr;
        result->ext_flags = result_nullable ? TV_ARRAY_EXT_NULLABLE : 0;
        result->nullbm = NULL;
        if (new_len > 0) {
            if (embed) {
                result->data = (uint8_t*)(result + 1);
            } else {
                result->data = (uint8_t*)tv_arr_data_alloc(core->gc, data_size);
                if (TV_UNLIKELY(!result->data)) {
                    fprintf(stderr, "typev: ARRAY_CONCAT out of memory\n");
                    return -1;
                }
                if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, result))) {
                    tv_arr_data_free(core->gc, result->data, data_size);
                    result->data = NULL;
                    fprintf(stderr, "typev: ARRAY_CONCAT finalizer out of memory\n");
                    return -1;
                }
            }
            if (arr1->len > 0)
                memcpy(result->data, arr1->data, arr1->len * esize);
            if (arr2->len > 0)
                memcpy(result->data + arr1->len * esize, arr2->data, arr2->len * esize);
            if (nullbm_bytes) {
                if (embed) {
                    tv_array_embed_nullbm(result, data_size);
                } else {
                    result->nullbm = TV_CALLOC(1, nullbm_bytes);
                    if (!result->nullbm) { fprintf(stderr, "typev: ARRAY_CONCAT nullbm out of memory\n"); return -1; }
                }
                memset(result->nullbm, 0, nullbm_bytes);
                if (arr1->nullbm && arr1->len > 0)
                    tv_arr_nb_copy(result->nullbm, arr1->nullbm, arr1->len);
                if (arr2->nullbm && arr2->len > 0)
                    tv_arr_nb_copy_range(result->nullbm, arr1->len, arr2->nullbm, 0, arr2->len);
            }
        } else {
            result->data = NULL;
        }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)result;
        if (result->isptr) {
            tv_gc_write_barrier_ptr(core->gc, result, NULL);
        }
    } NEXT;

    TARGET(ARRAY_INDEX_OF): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint8_t esize = arr->esize;
        int64_t result = -1;
        uint8_t* data = arr->data;
        uint64_t len = arr->len;
        if (arr->nullbm) {
            int needle_is_null = (NB && NB_GET(BI + c)) ? 1 : 0;
            switch (esize) {
            case 1: {
                uint8_t needle = R[c].u8;
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { result = (int64_t)i; break; }
                    } else {
                        if (!slot_is_null && data[i] == needle) { result = (int64_t)i; break; }
                    }
                }
            } break;
            case 4: {
                uint32_t needle = R[c].u32;
                uint32_t* d32 = (uint32_t*)data;
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { result = (int64_t)i; break; }
                    } else {
                        if (!slot_is_null && d32[i] == needle) { result = (int64_t)i; break; }
                    }
                }
            } break;
            case 8: {
                uint64_t needle = R[c].u64;
                uint64_t* d64 = (uint64_t*)data;
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { result = (int64_t)i; break; }
                    } else {
                        if (!slot_is_null && d64[i] == needle) { result = (int64_t)i; break; }
                    }
                }
            } break;
            default: {
                uint8_t needle[8];
                memcpy(needle, &R[c], esize);
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { result = (int64_t)i; break; }
                    } else {
                        if (!slot_is_null && memcmp(data + i * esize, needle, esize) == 0) {
                            result = (int64_t)i; break;
                        }
                    }
                }
            } break;
            }
        } else {
            if (arr->isptr && esize == 8 && R[c].ptr &&
                (tvgc_hdr_load((void*)R[c].ptr) & TVGC_TYPE_MASK) == TV_OBJ_STRING) {
                result = tv_find_first_str((const uint64_t*)data, len,
                                           (tv_string*)R[c].ptr);
            } else {
            switch (esize) {
            case 1:
                result = tv_find_first_u8(data, len, R[c].u8);
                break;
            case 4:
                result = tv_find_first_u32((const uint32_t*)data, len, R[c].u32);
                break;
            case 8:
                result = tv_find_first_u64((const uint64_t*)data, len, R[c].u64);
                break;
            default: {
                uint8_t needle[8];
                memcpy(needle, &R[c], esize);
                for (uint64_t i = 0; i < len; i++) {
                    if (memcmp(data + i * esize, needle, esize) == 0) {
                        result = (int64_t)i; break;
                    }
                }
            } break;
            }
            }
        }
        ASSERT_WREG(a);
        R[a].i64 = result;
    } NEXT;

    TARGET(ARRAY_CONTAINS): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint8_t esize = arr->esize;
        uint8_t* data = arr->data;
        uint64_t len = arr->len;
        int found = 0;
        if (arr->nullbm) {
            int needle_is_null = (NB && NB_GET(BI + c)) ? 1 : 0;
            switch (esize) {
            case 1: {
                uint8_t needle = R[c].u8;
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { found = 1; break; }
                    } else {
                        if (!slot_is_null && data[i] == needle) { found = 1; break; }
                    }
                }
            } break;
            case 4: {
                uint32_t needle = R[c].u32;
                uint32_t* d32 = (uint32_t*)data;
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { found = 1; break; }
                    } else {
                        if (!slot_is_null && d32[i] == needle) { found = 1; break; }
                    }
                }
            } break;
            case 8: {
                uint64_t needle = R[c].u64;
                uint64_t* d64 = (uint64_t*)data;
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { found = 1; break; }
                    } else {
                        if (!slot_is_null && d64[i] == needle) { found = 1; break; }
                    }
                }
            } break;
            default: {
                uint8_t needle[8];
                memcpy(needle, &R[c], esize);
                for (uint64_t i = 0; i < len; i++) {
                    int slot_is_null = TV_ARR_NB_GET(arr, i) ? 1 : 0;
                    if (needle_is_null) {
                        if (slot_is_null) { found = 1; break; }
                    } else {
                        if (!slot_is_null && memcmp(data + i * esize, needle, esize) == 0) {
                            found = 1; break;
                        }
                    }
                }
            } break;
            }
        } else if (arr->isptr && esize == 8 && R[c].ptr &&
                   (tvgc_hdr_load((void*)R[c].ptr) & TVGC_TYPE_MASK) == TV_OBJ_STRING) {
            found = tv_find_first_str((const uint64_t*)data, len,
                                      (tv_string*)R[c].ptr) >= 0;
        } else {
            switch (esize) {
            case 1:
                found = tv_find_first_u8(data, len, R[c].u8) >= 0;
                break;
            case 4:
                found = tv_find_first_u32((const uint32_t*)data, len, R[c].u32) >= 0;
                break;
            case 8:
                found = tv_find_first_u64((const uint64_t*)data, len, R[c].u64) >= 0;
                break;
            default: {
                uint8_t needle[8];
                memcpy(needle, &R[c], esize);
                for (uint64_t i = 0; i < len; i++) {
                    if (memcmp(data + i * esize, needle, esize) == 0) {
                        found = 1; break;
                    }
                }
            } break;
            }
        }
        ASSERT_WREG(a);
        R[a].u64 = (uint64_t)found;
    } NEXT;


    TARGET(STR_EALLOC): {
        uint8_t a = bc_a(inst);
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)prog->empty_literal;

    } NEXT;

    TARGET(STR_ALLOC): {
        core->gc_saved_pc = pc - 1;
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        uint32_t str_idx = core->const_base[-(int32_t)d];
        if (str_idx >= prog->num_strings) {
            fprintf(stderr, "typev: STR_ALLOC invalid string index %u (num_strings=%u)\n",
                    str_idx, prog->num_strings);
            return -1;
        }
        tv_string* str = (tv_string*)tv_op_str_alloc(core, str_idx);
        if (!str) { fprintf(stderr, "typev: STR_ALLOC out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)str;
    } NEXT;

    TARGET(STR_BALLOC): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        tv_string* str;
        if (tv_str_from_bytes(core->gc, arr ? arr->data : NULL, arr ? arr->len : 0, c, &str) < 0) {
            fprintf(stderr, "typev: STR_BALLOC out of memory\n");
            return -1;
        }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)str;
    } NEXT;

    TARGET(STR_OP): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst);
        uint8_t mode = a >> 6;
        uint8_t sub  = a & 0x3F;
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);

        if (mode == 0 && sub == STR_SUB_MESSAGE_COPY) {
            if (tv_message_copy(core, b, c) < 0) return TV_RUN_ERROR;
        } else if (mode == 0) {
            tv_string* src = (tv_string*)R[c].ptr;
            if (TV_UNLIKELY(!src)) goto L_illegal_access;
            if (tv_str_unary_dispatch(core, sub, b, src) < 0)
                return TV_RUN_ERROR;
        } else {
            tv_string* str = (tv_string*)R[b].ptr;
            if (TV_UNLIKELY(!str)) goto L_illegal_access;
            tv_reg arg;
            if (mode == 1) {
                arg = R[c];
            } else if (mode == 2) {
                arg.u64 = (uint64_t)c;
            } else {
                uint32_t str_idx = core->const_base[-(int32_t)(uint16_t)c];
                tv_loaded_string* ls = &prog->strings[str_idx];
                arg.ptr = (uintptr_t)ls;
            }
            if (tv_str_binary_dispatch(core, sub, b, str, arg, mode) < 0)
                return TV_RUN_ERROR;
        }
    } NEXT;

    TARGET(STR_CAT_S_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        tv_string* rhs = (tv_string*)R[c].ptr;
        if (TV_UNLIKELY(!rhs)) goto L_illegal_access;
        tv_string* res = str_cat_buf(core, lhs, rhs->data, rhs->len, rhs->char_count);
        if (!res) { fprintf(stderr, "typev: STR_CAT_S_R out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_S_K): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        uint32_t str_idx = core->const_base[-(int32_t)(uint16_t)c];
        if (str_idx >= prog->num_strings) {
            fprintf(stderr, "typev: STR_CAT_S_K invalid string index %u\n", str_idx);
            return -1;
        }
        tv_loaded_string* rhs = &prog->strings[str_idx];
        tv_string* res = str_cat_buf(core, lhs, rhs->data, rhs->length,
                                     tv_utf8_codepoint_count((const uint8_t*)rhs->data, rhs->length));
        if (!res) { fprintf(stderr, "typev: STR_CAT_S_K out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_I_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        char buf[24];
        char* end = itoa_i64_yy(R[c].i64, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_I_R out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_I_K): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        int32_t val = (int32_t)core->const_base[-(int32_t)(uint16_t)c];
        char buf[12];
        char* end = itoa_i32_yy(val, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_I_K out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_U_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        char buf[24];
        char* end = itoa_u64_yy(R[c].u64, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_U_R out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_U_K): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        uint32_t val = core->const_base[-(int32_t)(uint16_t)c];
        char buf[12];
        char* end = itoa_u32_yy(val, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_U_K out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_F_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        char buf[32];
        char* end = yy_double_to_string((double)R[c].f32, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_F_R out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_F_K): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        uint32_t raw = core->const_base[-(int32_t)(uint16_t)c];
        float fval;
        memcpy(&fval, &raw, sizeof(float));
        char buf[32];
        char* end = yy_double_to_string((double)fval, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_F_K out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_D_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        char buf[32];
        char* end = yy_double_to_string(R[c].f64, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_D_R out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_D_K): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        uint64_t raw64 = get_constant_64(core->const_base, (uint16_t)c);
        double dval;
        memcpy(&dval, &raw64, sizeof(double));
        char buf[32];
        char* end = yy_double_to_string(dval, buf);
        size_t rlen = (size_t)(end - buf);
        tv_string* res = str_cat_buf(core, lhs, buf, rlen, rlen);
        if (!res) { fprintf(stderr, "typev: STR_CAT_D_K out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;

    TARGET(STR_CAT_PTR_R): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) goto L_illegal_access;
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "0x%"PRIx64, (uint64_t)R[c].ptr);
        tv_string* res = str_cat_buf(core, lhs, buf, (size_t)n, (uint64_t)n);
        if (!res) { fprintf(stderr, "typev: STR_CAT_PTR_R out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)res;

    } NEXT;


    TARGET(CLOSURE_ALLOC): {
        core->gc_saved_pc = pc - 1;
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        uint32_t func_idx_chk = core->const_base[-(int32_t)d];
        if (func_idx_chk >= prog->num_functions) {
            fprintf(stderr, "typev: CLOSURE_ALLOC invalid func index %u\n", func_idx_chk);
            return -1;
        }
        tv_closure* cl = (tv_closure*)tv_op_closure_alloc(core, d);
        if (!cl) { fprintf(stderr, "typev: CLOSURE_ALLOC out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)cl;
    } NEXT;

    TARGET(CLOSURE_PUSH_ENV): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_closure* cl = (tv_closure*)R[a].ptr;
        if (TV_UNLIKELY(!cl)) goto L_illegal_access;
        uint8_t idx = cl->envcounter;
        cl->ups[idx] = R[b];
        if (NB && NB_GET(BI + b)) {
            cl->upbm[idx >> 3] |= (uint8_t)(1u << (idx & 7));
        }
        cl->envcounter = idx + 1;
    } NEXT;

    TARGET(CLOSURE_PUSH_ENV_PTR): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_closure* cl = (tv_closure*)R[a].ptr;
        if (TV_UNLIKELY(!cl)) goto L_illegal_access;
        cl->ups[cl->envcounter].ptr = R[b].ptr;
        TV_CLOSURE_UPVAL_SET_PTR(cl->ptrf, cl->envcounter);
        cl->envcounter++;
        tv_gc_write_barrier_ptr(core->gc, cl, (void*)R[b].ptr);
    } NEXT;

    TARGET(CLOSURE_CALL): {
        fprintf(stderr, "typev: CLOSURE_CALL is a dead opcode (use FS_CALL_CL)\n");
        return TV_RUN_ERROR;
    } NEXT;



    TARGET(CORO_ALLOC): {
        core->gc_saved_pc = pc - 1;
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        uint32_t func_idx_chk = core->const_base[-(int32_t)d];
        if (func_idx_chk >= prog->num_functions) {
            fprintf(stderr, "typev: CORO_ALLOC invalid func index %u\n", func_idx_chk);
            return -1;
        }
        tv_coroutine* coro = (tv_coroutine*)tv_op_coro_alloc(core, d);
        if (!coro) { fprintf(stderr, "typev: CORO_ALLOC out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)coro;
    } NEXT;

    TARGET(CORO_ALLOC_FROM): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_closure* cl = (tv_closure*)R[b].ptr;
        if (TV_UNLIKELY(!cl)) goto L_illegal_access;
        tv_coroutine* coro = (tv_coroutine*)tv_op_coro_alloc_from(core, cl);
        if (!coro) { fprintf(stderr, "typev: CORO_ALLOC_FROM out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)coro;
    } NEXT;

    TARGET(CORO_STATE): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        tv_coroutine* coro = (tv_coroutine*)R[b].ptr;
        if (TV_UNLIKELY(!coro)) goto L_illegal_access;
        ASSERT_WREG(a);
        R[a].u64 = (uint64_t)(uint8_t)coro->state;

    } NEXT;

    TARGET(CORO_CALL): {
        uint8_t a = bc_a(inst);
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        if (TV_UNLIKELY(!coro)) goto L_illegal_access;
        if (coro->state == TV_COROUTINE_FINISHED) {
            fprintf(stderr, "typev: CORO_CALL on finished coroutine\n");
            return -1;
        }
        TV_SAN_WRITE(coro, "a coroutine (resume)");
        coro->state = TV_COROUTINE_RUNNING;
        core->activeCoroutine = coro;

        coro->saved_caller_regfile = core->active_regfile;
        coro->saved_caller_base_index = BI;
        coro->saved_caller_max_reg = core->current_max_reg;
        coro->saved_caller_func_idx = core->current_func_idx;
        coro->saved_caller_pc = pc;

        core->active_regfile   = &coro->regfile;
        core->bnt_null_bits_cache = coro->regfile.null_bits;
        core->current_max_reg  = coro->current_max_reg;
        core->current_func_idx = coro->current_func_idx;
        core->base             = &coro->regfile.regs[coro->base_index];
        core->const_base       = coro->saved_kbase;
        pc = (uint32_t*)(uintptr_t)coro->ip;
        R  = core->base;
        BNT_REFRESH();

#ifdef TV_DEBUG_MAX_REG
        _dmr = coro->current_max_reg;
#endif
        if (coro->closure) {
            tv_closure* cl = coro->closure;
            uint8_t offset = cl->offset;
            for (uint8_t i = 0; i < cl->envsize; i++) {
#ifdef TV_DEBUG_MAX_REG
                if ((uint8_t)(i + offset) > coro->current_max_reg) {
                    fprintf(stderr, "MAX_REG VIOLATION: CORO_CALL env inject slot %u > max_reg %u\n",
                            (unsigned)(i + offset), (unsigned)coro->current_max_reg);
                    abort();
                }
#endif
                coro->regfile.regs[coro->base_index + i + offset] = cl->ups[i];
                if (NB) {
                    uint32_t abs_slot = coro->base_index + i + offset;
                    if ((cl->upbm[i >> 3] >> (i & 7)) & 1) NB_SET(abs_slot);
                    else NB_CLR(abs_slot);
                }
            }
        }
    } NEXT;

    TARGET(CORO_YIELD): {
        tv_coroutine* coro = (tv_coroutine*)((char*)core->active_regfile - offsetof(tv_coroutine, regfile));
        coro->state = TV_COROUTINE_SUSPENDED;
        coro->ip = (uint64_t)(uintptr_t)pc;

        tv_gc_write_barrier_ptr(core->gc, coro, NULL);

        coro->base_index       = BI;
        coro->current_max_reg  = core->current_max_reg;
        coro->current_func_idx = core->current_func_idx;
        coro->saved_kbase      = core->const_base;


        core->active_regfile   = coro->saved_caller_regfile;
        core->current_max_reg  = coro->saved_caller_max_reg;
        core->current_func_idx = coro->saved_caller_func_idx;
        core->base             = &core->active_regfile->regs[coro->saved_caller_base_index];
        core->const_base       = TV_FN_KBASE(prog, &prog->functions[core->current_func_idx]);
        pc = coro->saved_caller_pc;
        R  = core->base;
        BNT_REFRESH();
#ifdef TV_DEBUG_MAX_REG
        _dmr = core->current_max_reg;
#endif
        core->activeCoroutine = coro;
    } NEXT;

    TARGET(CORO_RETURN): {
        tv_coroutine* coro = (tv_coroutine*)((char*)core->active_regfile - offsetof(tv_coroutine, regfile));
        coro->state = TV_COROUTINE_FINISHED;
        coro->ip = (uint64_t)(uintptr_t)pc;

        coro->base_index       = BI;
        coro->current_max_reg  = core->current_max_reg;
        coro->current_func_idx = core->current_func_idx;
        coro->saved_kbase      = core->const_base;


        core->active_regfile   = coro->saved_caller_regfile;
        core->current_max_reg  = coro->saved_caller_max_reg;
        core->current_func_idx = coro->saved_caller_func_idx;
        core->base             = &core->active_regfile->regs[coro->saved_caller_base_index];
        core->const_base       = TV_FN_KBASE(prog, &prog->functions[core->current_func_idx]);
        pc = coro->saved_caller_pc;
        R  = core->base;
        BNT_REFRESH();
#ifdef TV_DEBUG_MAX_REG
        _dmr = core->current_max_reg;
#endif
        core->activeCoroutine = coro;
    } NEXT;

    TARGET(CORO_RESET): {
        uint8_t a = bc_a(inst);
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        if (TV_UNLIKELY(!coro)) goto L_illegal_access;
        TV_SAN_WRITE(coro, "a coroutine (reset)");
        if (coro->closure) {
            coro->ip = (uint64_t)(uintptr_t)coro->closure->faddr;
            coro->current_func_idx = coro->closure->func_index;
            coro->saved_kbase = TV_FN_KBASE(prog, &prog->functions[coro->closure->func_index]);
        } else {
            coro->ip = (uint64_t)(uintptr_t)coro->entry_base;
            coro->saved_kbase = TV_KBASE_FOR_CODE(prog, coro->entry_base);
        }
        coro->state = TV_COROUTINE_CREATED;
        coro->base_index = 0;
        coro->current_max_reg = coro->entry_max_reg;
        if (coro->regfile.null_bits) {
            memset(coro->regfile.null_bits, 0,
                   TV_NB_WORDS(coro->regfile.capacity + TV_STACK_EXTRA) * sizeof(uint64_t));
        }
    } NEXT;

    TARGET(CORO_FINISH): {
        uint8_t a = bc_a(inst);
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        if (TV_UNLIKELY(!coro)) goto L_illegal_access;
        TV_SAN_WRITE(coro, "a coroutine (finish)");
        coro->state = TV_COROUTINE_FINISHED;
    } NEXT;

    TARGET(CORO_FN_ALLOC): {
        uint8_t a = bc_a(inst);
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        if (TV_UNLIKELY(!coro)) goto L_illegal_access;
    } NEXT;

    TARGET(CORO_SET_ARG): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        if (TV_UNLIKELY(!coro)) goto L_illegal_access;
        if (__builtin_expect(c > coro->current_max_reg, 0)) return TV_RUN_ERROR;
        TV_SAN_WRITE(coro, "a coroutine argument");
        coro->regfile.regs[c].u64 = R[b].u64;
        tv_gc_write_barrier_ptr(core->gc, coro, NULL);
    } NEXT;


    TARGET(PROC_SPAWN): {
        uint8_t a = bc_a(inst);
        uint16_t d = bc_d(inst);
        uint32_t func_idx = core->const_base[-(int32_t)d];
        tv_process* child = (tv_process*)tv_op_proc_spawn(core, func_idx);
        if (TV_UNLIKELY(!child)) {
            if (func_idx >= core->program->num_functions) {
                fprintf(stderr, "typev: PROC_SPAWN failed for function %u (bad index)\n", func_idx);
                return TV_RUN_ERROR;
            }
            goto spawn_full;
        }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)child;
    } NEXT;

    TARGET(PROC_SPAWN_CL): {
        if (TV_UNLIKELY(core->guard_bounce)) { core->resume_pc = pc - 1; return TV_GUARD_STEP; }
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_closure* cl = (tv_closure*)R[b].ptr;
        if (TV_UNLIKELY(!cl)) goto L_illegal_access;
        tv_process* child = (tv_process*)tv_op_proc_spawn_cl(core, cl);
        if (TV_UNLIKELY(!child)) goto spawn_full;
        TV_SAN_CHECK(tv_san_share(core, child, cl, pc));
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)child;
    } NEXT;

    spawn_full: {
        /* Both engines enter here. Skip the contiguous argument words
         * (including native SET_ARG) and leave the handle allocation at
         * the START or RUN_AWAIT safepoint emitted by tc_emit. */
        R[bc_a(inst)].ptr = 0;
        while (bc_op(*pc) == PROC_SET_ARG || bc_op(*pc) == PROC_SET_ARG_CHAN ||
               bc_op(*pc) == PROC_SET_ARG_PTR || bc_op(*pc) == PROC_SET_ARG_NB)
            ++pc;
    } NEXT;

    TARGET(PROC_SET_ARG): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_op_proc_set_arg((tv_process*)R[a].ptr, c, R[b]);
    } NEXT;

    TARGET(PROC_SET_ARG_CHAN): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_op_proc_set_arg_chan(core, (tv_process*)R[a].ptr, c,
                                (tv_channel*)R[b].ptr);
    } NEXT;

    TARGET(PROC_SET_ARG_PTR): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        TV_SAN_CHECK(tv_san_share(core, (tv_process*)R[a].ptr, (void*)R[b].ptr, pc));
        if (TV_UNLIKELY(core->guard_bounce)) tv_guard_note_arg(core, (tv_process*)R[a].ptr, (void*)R[b].ptr);
        tv_op_proc_set_arg_ptr(core, (tv_process*)R[a].ptr, c,
                               (void*)R[b].ptr);
    } NEXT;

    TARGET(PROC_START): {
        if (TV_UNLIKELY(core->guard_bounce)) { core->resume_pc = pc - 1; return TV_GUARD_STEP; }
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst);
        uint16_t d = bc_d(inst);
        tv_process* child = (tv_process*)R[a].ptr;
        tv_proc_wrapper* wrapper = (tv_proc_wrapper*)tv_op_proc_start(
            core, child, (uint8_t)((d & 1) != 0));
        if (TV_UNLIKELY(!wrapper && (d & 1) == 0)) {
            fprintf(stderr, "typev: PROC_START out of memory for the handle\n");
            return TV_RUN_ERROR;
        }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)wrapper;
    } NEXT;

    TARGET(PROC_AWAIT): {
        if (TV_UNLIKELY(core->guard_bounce)) { core->resume_pc = pc - 1; return TV_GUARD_STEP; }
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_proc_wrapper* wrapper = (tv_proc_wrapper*)R[b].ptr;
        tv_process* this_proc = (tv_process*)core->owner_process;

        tv_check_pending_adoption(core);

        {
            uint8_t wstate = atomic_load_explicit(&wrapper->state, memory_order_acquire);
            if (wstate == TV_PROC_WRAPPER_COMPLETED) {
                ASSERT_WREG(c);
                R[c].u64 = (uint64_t)wrapper->exit_status;

                tv_check_pending_adoption(core);
                TV_TRACE_AWAIT(wrapper, 1, this_proc ? this_proc->pid : 0);
                goto next_proc_await;
            }
            TV_DBG("[DBG][await] pid=%u SLOW PATH wrapper=%p state=%u pid_in_wrapper=%u\n",
                    this_proc ? this_proc->pid : 0, (void*)wrapper, wstate, wrapper->pid);
        }

        while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                         memory_order_acquire)) {
            tv_cpu_pause();
        }

        if (atomic_load_explicit(&wrapper->state, memory_order_acquire)
                == TV_PROC_WRAPPER_COMPLETED) {
            R[c].u64 = (uint64_t)wrapper->exit_status;
            atomic_store_explicit(&wrapper->await_lock, 0,
                                  memory_order_release);
            tv_check_pending_adoption(core);
            TV_TRACE_AWAIT(wrapper, 2, this_proc ? this_proc->pid : 0);
            goto next_proc_await;
        }

        BODY_AWAIT_GUARD(this_proc, wrapper)
        tv_await_join(wrapper, this_proc, c);
        TV_DBG("[DBG][await] pid=%u BLOCKING on wrapper=%p wrapper_pid=%u\n",
                this_proc ? this_proc->pid : 0, (void*)wrapper, wrapper->pid);
        atomic_store_explicit(&wrapper->await_lock, 0, memory_order_release);

        core->resume_pc = pc;
        if (!tv_ps_park_on(&this_proc->packed_state, TV_PROC_WAITING_JOIN,
                           (uintptr_t)wrapper->pid + 1, true)) {
            tv_await_leave(this_proc);
            return tv_kill_exit(this_proc);
        }
        if (tv_await_recheck(wrapper, this_proc, c, R)) {
            TV_TRACE_AWAIT(wrapper, 4, this_proc ? this_proc->pid : 0);
            goto next_proc_await;
        }
        TV_TRACE_AWAIT(wrapper, 5, this_proc ? this_proc->pid : 0);
        return TV_BLOCKED;

    next_proc_await:;
        while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                         memory_order_acquire)) {
            tv_cpu_pause();
        }
        atomic_store_explicit(&wrapper->header._gc_immortal, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&wrapper->await_lock, 0, memory_order_release);
        wrapper_release_pid_ref_w(wrapper, core->runtime,
                                  (struct tv_worker*)core->current_worker);
    } NEXT;

    TARGET(PROC_TRY_AWAIT): {
        if (TV_UNLIKELY(core->guard_bounce)) { core->resume_pc = pc - 1; return TV_GUARD_STEP; }
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_proc_wrapper* wrapper = (tv_proc_wrapper*)R[b].ptr;

        tv_check_pending_adoption(core);

        ASSERT_WREG(c);
        if (atomic_load_explicit(&wrapper->state, memory_order_acquire)
                != TV_PROC_WRAPPER_COMPLETED) {
            ASSERT_WREG(a);
            R[c].u64 = TV_PROC_STATUS_RUNNING;
            R[a].u64 = 0;
            if (NB != NULL) NB_CLR(BI + a);
            pc++;
            NEXT;
        }
        R[c].u64 = (uint64_t)wrapper->exit_status;

        while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                         memory_order_acquire)) {
            tv_cpu_pause();
        }
        atomic_store_explicit(&wrapper->header._gc_immortal, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&wrapper->await_lock, 0, memory_order_release);
        wrapper_release_pid_ref_w(wrapper, core->runtime,
                                  (struct tv_worker*)core->current_worker);
    } NEXT;

    TARGET(PROC_YIELD): {
        if (core->owner_process) {
            core->resume_pc = pc;
            return TV_PREEMPT;
        }
    } NEXT;

    TARGET(PROC_SELF): {
        uint8_t a = bc_a(inst);
        tv_process* this_proc = (tv_process*)core->owner_process;
        if (this_proc) {
            ASSERT_WREG(a);
            R[a].u64 = this_proc->public_pid;
        } else {
            R[a].u64 = 0;
        }

    } NEXT;

    TARGET(PROC_PID): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_proc_wrapper* w = (tv_proc_wrapper*)R[b].ptr;
        ASSERT_WREG(a);
        R[a].u64 = w ? w->public_pid : 0;
    } NEXT;

    TARGET(PROC_KILL): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_proc_wrapper* w_kill = (tv_proc_wrapper*)R[a].ptr;
        if (w_kill) {
            tv_runtime* rt = (tv_runtime*)core->runtime;
            tv_process* target = tv_pid_table_get_ref(&rt->pid_table,
                                                      w_kill->pid);
            int kill_pinned = (target != NULL);
            if (target && tv_pid_recycled(&rt->pid_table, w_kill->pid, w_kill->pid_gen)) target = NULL;
            if (target == (tv_process*)core->owner_process) target = NULL;
            if (target) {
                uint8_t exit_status = (uint8_t)R[b].u64;
                tv_proc_kill(target, exit_status, rt);
            }
            if (kill_pinned) tv_pid_ref_dec(rt, w_kill->pid);
        }
    } NEXT;

    TARGET(PROC_GET_RET): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_proc_wrapper* w_ret = (tv_proc_wrapper*)R[b].ptr;
        ASSERT_WREG(a);
        R[a] = w_ret->result;
        TV_TRACE_GETRET(w_ret, w_ret->result.u64,
                        atomic_load_explicit(&w_ret->state, memory_order_relaxed),
                        atomic_load_explicit(&w_ret->header._gc_immortal,
                                             memory_order_relaxed),
                        w_ret->pid);

    } NEXT;

    TARGET(PROC_GET_RET_PTR): {
        if (TV_UNLIKELY(core->guard_bounce)) { core->resume_pc = pc - 1; return TV_GUARD_STEP; }
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_proc_wrapper* w_ret = (tv_proc_wrapper*)R[b].ptr;

        tv_check_pending_adoption(core);

        ASSERT_WREG(a);
        R[a] = w_ret->result;
        TV_SAN_CHECK(if (w_ret->result_is_ptr) tv_san_result(core, (void*)R[a].ptr, pc));
#ifdef TVGC_ASAN
        { static _Atomic int cached_dbg = -1;
          int dbg = atomic_load_explicit(&cached_dbg, memory_order_relaxed);
          if (dbg < 0) {
              dbg = tv_env_first("TVGC_DBG_IMMORTAL") == '1';
              atomic_store_explicit(&cached_dbg, dbg, memory_order_relaxed);
          }
          if (dbg && w_ret->result_is_ptr && w_ret->result.ptr) {
              void* rp = (void*)(uintptr_t)w_ret->result.ptr;
              tvgc_arena* ra = tvgc_resolve(core->gc, rp);
              if (!ra) {
                  fprintf(stderr, "[GETDBG] pid=%u result=%p NOT RESOLVED by parent gc (in_cage=%d)\n",
                          w_ret->pid, rp, tvgc_in_cage(rp));
              } else {
                  size_t cell = tvgc_cell_of(rp);
                  int blk = tvgc_bm_test(tvgc_arena_block_bm(ra), cell);
                  int mrk = tvgc_bm_test(tvgc_arena_mark_bm(ra), cell);
                  if (!blk)
                      fprintf(stderr, "[GETDBG] pid=%u result=%p arena=%p owner=%p (parent gc=%p) blk=%d mrk=%d -- FREED CELL\n",
                              w_ret->pid, rp, (void*)ra,
                              atomic_load_explicit(&ra->owner,
                                                   memory_order_relaxed),
                              (void*)core->gc, blk, mrk);
              }
          }
        }
#endif
        ASSERT_BNT_NB();
        if (NB != NULL) {
            uint32_t abs_a = BI + a;
            if (w_ret->result_is_null) {
                NB_SET(abs_a);
            } else {
                NB_CLR(abs_a);
            }
        }
        TV_TRACE_GETRET(w_ret, w_ret->result.u64,
                        atomic_load_explicit(&w_ret->state, memory_order_relaxed),
                        atomic_load_explicit(&w_ret->header._gc_immortal,
                                             memory_order_relaxed),
                        w_ret->pid);
    } NEXT;


    TARGET(PROC_NOTIFY): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_process* self = (tv_process*)core->owner_process;
        tv_proc_wrapper* w_n = (tv_proc_wrapper*)R[a].ptr;
        tv_channel* tx_n = (tv_channel*)R[b].ptr;
        ASSERT_WREG(c);
        R[c].u64 = (uint64_t)(uint32_t)tv_proc_notify(
            self, w_n, tx_n, (tv_runtime*)core->runtime);
    } NEXT;

    TARGET(IMG_ALLOC): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        void* im = tv_op_image_alloc(core, d);
        if (!im) { fprintf(stderr, "typev: IMG_ALLOC invalid func index or out of memory\n"); return -1; }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)im;
    } NEXT;

    TARGET(IMG_PUSH): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (!tv_op_image_push((void*)R[a].ptr, R[b], NB && NB_GET(BI + b))) goto L_illegal_access;
    } NEXT;

    TARGET(CLOSE_ON_DROP): {
        uint8_t a = bc_a(inst), b = bc_b(inst);
        if (!tv_op_close_on_drop(core, (void*)R[a].ptr, (tv_channel*)R[b].ptr)) goto L_illegal_access;
    } NEXT;

    TARGET(MB_POST): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        const uint32_t* words = pc;
        pc += 1 + (c + 3) / 4;                         /* past the const index and the capture words */
        core->resume_pc = pc;
        int st = tv_op_mb_post(core, words, a, b, c);
        if (st == TV_CHAN_BLOCKED) return TV_BLOCKED;
        if (st == TV_CHAN_KILLED) {
            if (((tv_process*)core->owner_process)->error_code == TV_ERR_NONE) ((tv_process*)core->owner_process)->error_code = TV_ERR_LINK_CASCADE;
            return TV_RUN_ERROR;
        }
        if (st < 0) return TV_RUN_ERROR;
        ASSERT_WREG(b);
        R[b].u64 = (uint64_t)(uint32_t)st;
        core->resume_pc = NULL;
    } NEXT;

    TARGET(SERVE): {
        uint32_t* next = NULL;
        int rc = tv_op_serve(core, pc - 1, &next);
        if (rc == TV_BLOCKED || rc == TV_PREEMPT) return rc;
        if (rc != 0) return TV_RUN_ERROR;
        pc = next;                                     /* the body, or past SERVE once the mailbox is done */
        R  = core->base;
        BNT_REFRESH();
    } NEXT;

    TARGET(ARENA_BEGIN): {
        if (!tv_message_boundary(core, inst)) return TV_RUN_ERROR;
    } NEXT;
    TARGET(ARENA_END): {
        if (!tv_message_end(core, bc_a(inst), bc_b(inst), bc_c(inst))) return TV_RUN_ERROR;
        core->arena_pending_msg = (void*)core->base[bc_a(inst)].ptr;
    } NEXT;
    TARGET(SHARED_SPAWN): {
        if (TV_UNLIKELY(core->guard_bounce)) { core->resume_pc = pc - 1; return TV_GUARD_STEP; }
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        uint32_t flags = *pc++;                        /* the value is a pointer when bit 0 is set */
        core->gc_saved_pc = pc - 2;
        ASSERT_WREG(a);
        R[a].ptr = 0;                                  /* named by the map: no stale value while it allocates */
        void* w = tv_op_shared_spawn(core, (tv_channel*)R[b].ptr, (void*)R[c].ptr, (int)(flags & 1));
        if (TV_UNLIKELY(!w)) { fprintf(stderr, "typev: SHARED_SPAWN failed (out of memory)\n"); return TV_RUN_ERROR; }
        TV_SAN_CHECK(tv_san_share_owner(core, (tv_proc_wrapper*)w, (void*)R[c].ptr, pc));
        R[a].ptr = (uintptr_t)w;
    } NEXT;

    TARGET(ASK): {
        uint32_t* next = NULL;
        int rc = tv_op_ask(core, pc - 1, &next);
        if (rc == TV_BLOCKED) return TV_BLOCKED;
        if (rc != 0) return TV_RUN_ERROR;
        pc = next;
    } NEXT;

    TARGET(ASK_TOKEN): {
        uint8_t a = bc_a(inst);
        ASSERT_WREG(a);
        R[a].u64 = tv_op_ask_token(core);
    } NEXT;

    TARGET(ASK_REPLY): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        uint32_t nb = c == 1 ? ((NB && NB_GET(BI + b)) ? TV_CHAN_NB_NULL : TV_CHAN_NB_PRESENT) : 0;
        tv_op_ask_reply(core, R[a].u64, R[b], nb, c);
    } NEXT;

    TARGET(ASK_WAIT): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        ASSERT_WREG(b);
        core->resume_pc = pc;                      /* a delivered reply resumes past here, R[b] written */
        int rc = tv_op_ask_wait(core, R[a].u64, b, R[c].u64);
        if (rc == 2) return TV_BLOCKED;
        if (rc < 0) return TV_RUN_ERROR;
        core->resume_pc = NULL;
    } NEXT;

    TARGET(PROC_GET_ERR): {
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_proc_wrapper* w_err = (tv_proc_wrapper*)R[a].ptr;
        ASSERT_WREG(b);
        ASSERT_WREG(c);
        int ended = atomic_load_explicit(&w_err->state, memory_order_acquire)
                    == TV_PROC_WRAPPER_COMPLETED;
        R[b].u64 = ended ? (uint64_t)w_err->error_code : 0;
        R[c].ptr = (ended && w_err->error_msg)
                 ? (uintptr_t)tv_string_new_copy(core, w_err->error_msg, w_err->error_msg_len)
                 : 0;
    } NEXT;


    TARGET(PROC_RUN_AWAIT): {
        if (TV_UNLIKELY(core->guard_bounce)) { core->resume_pc = pc - 1; return TV_GUARD_STEP; }
        core->gc_saved_pc = pc - 1;
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        (void)b;
        tv_process* child = (tv_process*)R[a].ptr;
        tv_process* this_proc = (tv_process*)core->owner_process;
        tv_runtime* rt = (tv_runtime*)core->runtime;

        if (TV_UNLIKELY(!child)) {
            tv_proc_wrapper* failed = tv_proc_table_full(core);
            if (!failed) return TV_RUN_ERROR;
            R[a].ptr = (uintptr_t)failed;
            R[c].u64 = failed->exit_status;
            NEXT;
        }
        tv_proc_wrapper* wrapper = proc_wrapper_alloc_init(core, child);
        if (TV_UNLIKELY(!wrapper)) {
            fprintf(stderr, "typev: PROC_RUN_AWAIT out of memory for the handle\n");
            if (child->parent)
                tv_process_release_parent(rt, core->current_worker,
                                          child->parent);
            if (tv_ps_claim_destroy(&child->packed_state))
                tv_process_destroy(rt, (tv_worker*)core->current_worker, child);
            return TV_RUN_ERROR;
        }
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)wrapper;

        TV_STAT_INC((tv_runtime*)core->runtime, wrappers_allocated);

        char stack_probe;
        tv_worker* w_ra = (tv_worker*)core->current_worker;
        if ((uintptr_t)&stack_probe < w_ra->stack_limit) {
            if (rt) {
                atomic_fetch_add_explicit(&rt->live_count, 1,
                                           memory_order_relaxed);
            }

            tv_worker* w_fb = (tv_worker*)core->current_worker;
            tv_scheduler_submit_local_spawn(w_fb, child);

            tv_check_pending_adoption(core);

            if (atomic_load_explicit(&wrapper->state, memory_order_acquire)
                    == TV_PROC_WRAPPER_COMPLETED) {
                ASSERT_WREG(c);
                R[c].u64 = (uint64_t)wrapper->exit_status;
                tv_check_pending_adoption(core);
                goto next_proc_run_await;
            }

            while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                             memory_order_acquire)) {
                tv_cpu_pause();
            }
            if (atomic_load_explicit(&wrapper->state, memory_order_acquire)
                    == TV_PROC_WRAPPER_COMPLETED) {
                R[c].u64 = (uint64_t)wrapper->exit_status;
                atomic_store_explicit(&wrapper->await_lock, 0,
                                      memory_order_release);
                tv_check_pending_adoption(core);
                goto next_proc_run_await;
            }
            BODY_AWAIT_GUARD(this_proc, wrapper)
            tv_await_join(wrapper, this_proc, c);
            atomic_store_explicit(&wrapper->await_lock, 0, memory_order_release);
            core->resume_pc = pc;
            if (!tv_ps_park_on(&this_proc->packed_state, TV_PROC_WAITING_JOIN,
                               (uintptr_t)wrapper->pid + 1, true)) {
                tv_await_leave(this_proc);
                return tv_kill_exit(this_proc);
            }
            if (tv_await_recheck(wrapper, this_proc, c, R)) {
                goto next_proc_run_await;
            }
            return TV_BLOCKED;
        }

        if (rt) {
            atomic_fetch_add_explicit(&rt->live_count, 1,
                                       memory_order_relaxed);
        }

        tv_core* child_core = &child->core;
        child_core->timeslice = TV_DEFAULT_QUANTUM;
        child_core->safepoint_counter = TV_GC_STEP_INTERVAL;
        child_core->current_worker = core->current_worker;
        child_core->scheduler = core->scheduler;
        child->current_worker_id = this_proc->current_worker_id;
        tv_ps_dispatch(&child->packed_state);

        int child_status = TV_UNLIKELY(tv_guard_on) ? tv_guard_run_child(child_core) : tv_core_run(child_core);
        if (TV_UNLIKELY(TV_MARKS_ON) && (child_status == TV_RUN_OK || child_status == TV_RUN_ERROR)) {
            if (TV_SAN_ON || child->guard_reader || child->result_is_ptr || child->guard_nkids) tv_san_end(child, child_status);
            else if (child->guard_bare) tv_guard_bare_end(child);
        }

        if (child_status == TV_RUN_OK || child_status == TV_RUN_ERROR) {

            tv_notify_node* child_notify;
            tv_mutex_lock(&child->notify_mutex);
            child_notify = child->notify_head;
            tv_mutex_unlock(&child->notify_mutex);
            if (child_core->gc->arena_count == 0 &&
                child_core->gc->huge.count == 0 &&
                child->num_foreign_refs == 0 &&
                child->inline_chan_ref_count == 0 &&
                child->chan_refs == NULL &&
                atomic_load_explicit(&child->owned_mb, memory_order_relaxed) == NULL &&
                child_notify == NULL &&
                (atomic_load_explicit(&child->child_refcount,
                    memory_order_acquire) & ~TV_CHILD_DEAD) == 0 &&
                atomic_load_explicit(&child_core->adoption_queue,
                    memory_order_acquire) == NULL)
            {
                uint8_t abbr_xs = (child_status == TV_RUN_OK) ? 0 : 1;
                tv_proc_settle_exit(child, abbr_xs);

                atomic_store_explicit((_Atomic uint8_t*)&wrapper->result_is_ptr,
                                      child->result_is_ptr,
                                      memory_order_relaxed);
                atomic_store_explicit((_Atomic uint8_t*)&wrapper->result_is_null,
                                      child->result_is_null,
                                      memory_order_relaxed);
                atomic_store_explicit((_Atomic uint64_t*)&wrapper->result.u64,
                                      child->result.u64,
                                      memory_order_release);
                wrapper->exit_status   = abbr_xs;
                wrapper->error_code    = child->error_code;
                if (child->error_msg) {
                    tv_proc_detach_error_message(child);
                    wrapper->error_msg     = child->error_msg;
                    wrapper->error_msg_len = child->error_msg_len;
                    child->error_msg = NULL;
                }
                atomic_store_explicit(&wrapper->state,
                    TV_PROC_WRAPPER_COMPLETED, memory_order_release);

                R[c].u64 = (uint64_t)abbr_xs;

                if (!child->parent && rt) {
                    rt->root_result        = child->result;
                    rt->root_exit_status   = abbr_xs;
                    rt->root_error_code    = child->error_code ? child->error_code : TV_ERR_GENERIC;
                    rt->root_result_is_ptr = child->result_is_ptr;
                }

                if (rt) {
                    uint32_t prev_live = atomic_fetch_sub_explicit(
                        &rt->live_count, 1, memory_order_release);
                    if (prev_live == 1) {
                        tv_scheduler* sched_abbr = (tv_scheduler*)core->scheduler;
                        tv_worker* mw_abbr = sched_abbr->main_worker;
                        if (mw_abbr) {
                            tv_worker_wake(mw_abbr);
                        }
                    }
                }

                tv_ps_mark_dead(&child->packed_state);

                if (rt) {
                    uint32_t cpid = child->pid;
                    uint32_t cppid = child->parent
                                     ? child->parent->pid : UINT32_MAX;
                    uint32_t cpgen = child->parent
                                     ? child->parent->pid_gen : 0;
                    uint8_t  cxs = abbr_xs;
                    tv_pid_table_on_death(&rt->pid_table, cpid, cppid,
                                          cpgen, cxs);
                    tv_pid_entry_maybe_recycle(&rt->pid_table, cpid);
                }

                if (child->parent) {
                    tv_process_release_parent(rt, core->current_worker,
                                              child->parent);
                }

                if (tv_ps_claim_destroy(&child->packed_state))
                    tv_process_destroy(rt, core->current_worker, child);

                goto next_proc_run_await;
            }
            else {
                handle_completion(child, child_status);

                if (rt) {
                    uint32_t prev_live = atomic_fetch_sub_explicit(
                        &rt->live_count, 1, memory_order_release);
                    if (prev_live == 1) {
                        tv_scheduler* sched_rda = (tv_scheduler*)core->scheduler;
                        tv_worker* mw_rda = sched_rda->main_worker;
                        if (mw_rda) {
                            tv_worker_wake(mw_rda);
                        }
                    }
                }

                R[c].u64 = (uint64_t)wrapper->exit_status;

                goto next_proc_run_await;
            }
        }
        else if (child_status == TV_PREEMPT) {
            tv_worker* w = (tv_worker*)core->current_worker;
            tv_ps_preempt(&child->packed_state);
            tv_scheduler_push_local(w, child);

            core->resume_pc = pc;

            while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                             memory_order_acquire)) {
                tv_cpu_pause();
            }
            BODY_AWAIT_GUARD(this_proc, wrapper)
            tv_await_join(wrapper, this_proc, c);
            atomic_store_explicit(&wrapper->await_lock, 0,
                                  memory_order_release);

            if (!tv_ps_park_on(&this_proc->packed_state, TV_PROC_WAITING_JOIN,
                               (uintptr_t)wrapper->pid + 1, true)) {
                tv_await_leave(this_proc);
                return tv_kill_exit(this_proc);
            }
            if (tv_await_recheck(wrapper, this_proc, c, R)) {
                goto next_proc_run_await;
            }
            return TV_BLOCKED;
        }
        else {

            core->resume_pc = pc;

            while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                             memory_order_acquire)) {
                tv_cpu_pause();
            }

            if (atomic_load_explicit(&wrapper->state, memory_order_acquire)
                    == TV_PROC_WRAPPER_COMPLETED) {
                atomic_store_explicit(&wrapper->await_lock, 0,
                                      memory_order_release);
                R[c].u64 = (uint64_t)wrapper->exit_status;
                goto next_proc_run_await;
            }

            BODY_AWAIT_GUARD(this_proc, wrapper)
            tv_await_join(wrapper, this_proc, c);
            atomic_store_explicit(&wrapper->await_lock, 0,
                                  memory_order_release);

            if (!tv_ps_park_on(&this_proc->packed_state, TV_PROC_WAITING_JOIN,
                               (uintptr_t)wrapper->pid + 1, true)) {
                tv_await_leave(this_proc);
                return tv_kill_exit(this_proc);
            }
            if (tv_await_recheck(wrapper, this_proc, c, R)) {
                goto next_proc_run_await;
            }
            return TV_BLOCKED;
        }

    next_proc_run_await:;
        while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                         memory_order_acquire)) {
            tv_cpu_pause();
        }
        atomic_store_explicit(&wrapper->header._gc_immortal, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&wrapper->await_lock, 0, memory_order_release);
        wrapper_release_pid_ref_w(wrapper, core->runtime,
                                  (struct tv_worker*)core->current_worker);
    } NEXT;


    TARGET(CHAN_NEW): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_channel* ch = (tv_channel*)tv_op_chan_new(core, R[b].u64, bc_c(inst));
        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)ch;
        TV_DBG_HOT("[DBG][op] CHAN_NEW pid=%u ch=%p cap=%llu\n",
                ((tv_process*)core->owner_process)->pid, (void*)ch, (unsigned long long)R[b].u64);
    } NEXT;

    TARGET(CHAN_SEND): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_channel* ch = (tv_channel*)R[a].ptr;
#ifdef TV_SCHED_INSTRUMENT
        ((tv_process*)core->owner_process)->si_channel_ops++;
#endif
        TV_DBG_HOT("[DBG][op] CHAN_SEND pid=%u ch=%p val=%llu\n",
                ((tv_process*)core->owner_process)->pid, (void*)ch, (unsigned long long)R[c].u64);
        core->resume_pc = pc;
        int rc = tv_op_chan_send(core, ch, R[c], b);
        if (rc == 2) return TV_BLOCKED;
        if (rc < 0) return TV_RUN_ERROR;
    } NEXT;

    TARGET(CHAN_RECV): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_channel* ch = (tv_channel*)R[b].ptr;
#ifdef TV_SCHED_INSTRUMENT
        ((tv_process*)core->owner_process)->si_channel_ops++;
#endif
        TV_DBG_HOT("[DBG][op] CHAN_RECV pid=%u ch=%p dest=%u\n",
                ((tv_process*)core->owner_process)->pid, (void*)ch, a);
        core->resume_pc = pc;
        int rc = tv_op_chan_recv(core, ch, a, c);
        if (rc == 2) return TV_BLOCKED;
        if (rc < 0) return TV_RUN_ERROR;
    } NEXT;

    TARGET(CHAN_CLOSE): {
        uint8_t a = bc_a(inst);
        tv_channel* ch = (tv_channel*)R[a].ptr;
        TV_DBG_HOT("[DBG][op] CHAN_CLOSE pid=%u ch=%p\n",
                ((tv_process*)core->owner_process)->pid, (void*)ch);
        tv_op_chan_close(core, ch);
    } NEXT;

    TARGET(CHAN_TRY_RECV): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_channel* ch = (tv_channel*)R[b].ptr;
        tv_process* this_proc = (tv_process*)core->owner_process;

        if (!ch) {
            fprintf(stderr, "FATAL: CHAN_TRY_RECV: NULL channel handle (typec invariant violated)\n");
            abort();
        }

        if (ch->mb) {                                  /* a mailbox's messages are in its ring */
            int mst = tv_mb_try_take(ch, this_proc, a);
            if (mst == TV_CHAN_KILLED) return TV_RUN_ERROR;
            ASSERT_WREG(c);
            R[c].u64 = (uint64_t)mst;
            goto chan_try_recv_done;
        }

        chan_lock(ch);

        {
        size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
        size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);

        if (ch->closed && t == h) {
            chan_unlock(ch);
            ASSERT_WREG(c);
            R[c].u64 = (uint64_t)TV_CHAN_CLOSED;


            goto chan_try_recv_done;
        }

        if (t > h) {
            tv_channel_slot* slot = &ch->buffer[h & ch->mask];
            ASSERT_WREG(a);
            R[a] = slot->value;
            tv_chan_nb_deliver(core, a, slot->export_handle, slot->sender_pid);

            if (slot->export_handle == TV_EXPORT_HANDLE_CHAN) {
                tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)slot->value.ptr);
            } else if (slot->export_handle) {

                tv_foreign_ref_add_lease(this_proc, (void*)slot->value.ptr,
                    slot->sender_pid, slot->export_handle,
                    slot->export_generation, slot->export_control);
                tv_pid_ref_dec((tv_runtime*)core->runtime,
                                slot->sender_pid);
            } else {

            }

            atomic_store_explicit(&ch->head, h + 1, memory_order_relaxed);

            tv_process* woken = NULL;
            while (ch->senders.head) {
                tv_wait_node* snode = wq_pop(&ch->senders);
                if (!snode) break;

                if (snode->select_token) {
                    tv_reg saved_value = snode->value;
                    uint32_t saved_export_handle = snode->export_handle;
                    uint32_t saved_sender_pid = snode->sender_pid;
                    uint32_t saved_export_generation = snode->export_generation;
                    tv_export_control* saved_export_control = snode->export_control;
                    tv_process* sel_woken = NULL;
                    if (chan_try_claim_select(snode, ch, &sel_woken)) {
                        continue;
                    }
                    {
                    size_t bt = atomic_load_explicit(&ch->tail, memory_order_relaxed);
                    tv_channel_slot* dest = &ch->buffer[bt & ch->mask];
                    dest->value = saved_value;
                    dest->export_handle = saved_export_handle;
                    dest->sender_pid = saved_sender_pid;
                    dest->export_generation = saved_export_generation;
                    dest->export_control = saved_export_control;
                    atomic_store_explicit(&ch->tail, bt + 1, memory_order_relaxed);
                    }
                    woken = sel_woken;
                } else {
                    size_t bt = atomic_load_explicit(&ch->tail, memory_order_relaxed);
                    tv_channel_slot* dest = &ch->buffer[bt & ch->mask];
                    dest->value = snode->value;
                    dest->export_handle = snode->export_handle;
                    dest->sender_pid = snode->sender_pid;
                    dest->export_generation = snode->export_generation;
                    dest->export_control = snode->export_control;
                    atomic_store_explicit(&ch->tail, bt + 1, memory_order_relaxed);

                    {
                    bool sn_ok = tv_ps_wake(&snode->process->packed_state, TV_PROC_WAITING_CHAN);
                    if (sn_ok) {
                        snode->process->core.base[snode->status_reg].u64 = TV_CHAN_OK;
                        woken = snode->process;
                    }
                    }
                    tv_wait_node_consume(snode);
                }
                break;
            }

            chan_unlock(ch);
            R[c].u64 = (uint64_t)TV_CHAN_OK;


            if (woken) {
                tv_worker* w = (tv_worker*)core->current_worker;
                if (w) {
                    if (tv_scheduler_handoff_local(w, woken))
                        tv_scheduler_notify_work(w->scheduler);
                } else {
                    tv_scheduler_submit(woken->core.scheduler, woken);
                }
            }
            goto chan_try_recv_done;
        }
        }

        {
            tv_process* woken = NULL;
            while (ch->senders.head) {
                tv_wait_node* snode = wq_pop(&ch->senders);
                if (!snode) break;

                if (snode->select_token) {
                    tv_reg saved_value = snode->value;
                    uint32_t saved_export_handle = snode->export_handle;
                    uint32_t saved_sender_pid = snode->sender_pid;
                    tv_process* sel_woken = NULL;
                    uint32_t saved_export_generation = snode->export_generation;
                    tv_export_control* saved_export_control = snode->export_control;
                    if (chan_try_claim_select(snode, ch, &sel_woken)) {
                        continue;
                    }
                    R[a] = saved_value;
                    tv_chan_nb_deliver(core, a, saved_export_handle, saved_sender_pid);
                    if (saved_export_handle == TV_EXPORT_HANDLE_CHAN) {
                        tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)saved_value.ptr);
                    } else if (saved_export_handle) {
                        tv_foreign_ref_add_lease(this_proc, (void*)saved_value.ptr,
                            saved_sender_pid, saved_export_handle,
                            saved_export_generation, saved_export_control);
                        tv_pid_ref_dec((tv_runtime*)core->runtime,
                                       saved_sender_pid);
                    } else {

                    }
                    woken = sel_woken;
                    chan_unlock(ch);

                    if (woken) {
                        tv_worker* w = (tv_worker*)core->current_worker;
                        if (w) {
                            if (tv_scheduler_handoff_local(w, woken))
                                tv_scheduler_notify_work(w->scheduler);
                        } else {
                            tv_scheduler_submit(woken->core.scheduler, woken);
                        }
                    }

                    R[c].u64 = (uint64_t)TV_CHAN_OK;
                    goto chan_try_recv_done;
                }

                R[a] = snode->value;
                tv_chan_nb_deliver(core, a, snode->export_handle, snode->sender_pid);
                if (snode->export_handle == TV_EXPORT_HANDLE_CHAN) {
                    tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)snode->value.ptr);
                } else if (snode->export_handle) {
                    tv_foreign_ref_add_lease(this_proc, (void*)snode->value.ptr,
                        snode->sender_pid, snode->export_handle,
                        snode->export_generation, snode->export_control);
                    tv_pid_ref_dec((tv_runtime*)core->runtime,
                                   snode->sender_pid);
                } else {

                }

                {
                    bool sn_ok = tv_ps_wake(&snode->process->packed_state, TV_PROC_WAITING_CHAN);
                    if (sn_ok) {
                        snode->process->core.base[snode->status_reg].u64 = TV_CHAN_OK;
                        woken = snode->process;
                    }
                }
                tv_wait_node_consume(snode);
                chan_unlock(ch);

                if (woken) {
                    tv_worker* w = (tv_worker*)core->current_worker;
                    if (w) {
                        if (tv_scheduler_handoff_local(w, woken))
                            tv_scheduler_notify_work(w->scheduler);
                    } else {
                        tv_scheduler_submit(woken->core.scheduler, woken);
                    }
                }

                R[c].u64 = (uint64_t)TV_CHAN_OK;

                goto chan_try_recv_done;
            }
        }

        chan_unlock(ch);
        R[c].u64 = (uint64_t)TV_CHAN_EMPTY;



    chan_try_recv_done:;
    } NEXT;

    TARGET(CHAN_TRY_SEND): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_channel* ch = (tv_channel*)R[a].ptr;
        tv_process* this_proc = (tv_process*)core->owner_process;

        if (!ch) {
            fprintf(stderr, "FATAL: CHAN_TRY_SEND: NULL channel handle (typec invariant violated)\n");
            abort();
        }

        chan_lock(ch);

        if (ch->closed) {
            chan_unlock(ch);
            R[c].u64 = (uint64_t)TV_CHAN_CLOSED;

            goto chan_try_send_done;
        }

        {
            tv_process* woken = NULL;
            int result = tv_channel_send_locked(ch, this_proc,
                                                 R[b], 0, &woken);
            if (result == TV_CHAN_OK) {
                chan_unlock(ch);
                R[c].u64 = (uint64_t)TV_CHAN_OK;

                if (woken) {
                    tv_worker* w = (tv_worker*)core->current_worker;
                    if (w) {
                        if (tv_scheduler_handoff_local(w, woken))
                            tv_scheduler_notify_work(w->scheduler);
                    } else {
                        tv_scheduler_submit(woken->core.scheduler, woken);
                    }
                }
                goto chan_try_send_done;
            }
        }

        chan_unlock(ch);
        R[c].u64 = (uint64_t)TV_CHAN_FULL;


    chan_try_send_done:;
    } NEXT;


    TARGET(SELECT_BEGIN): {
        uint8_t a = bc_a(inst);
        uint16_t d = bc_d(inst);
        tv_process* this_proc = (tv_process*)core->owner_process;
#ifdef TV_SCHED_INSTRUMENT
        this_proc->si_channel_ops++;
#endif
        TV_DBG_HOT("[DBG][op] SELECT_BEGIN pid=%u cases=%u\n", this_proc->pid, d);

        tv_select_ctx* ctx = &this_proc->inline_select_ctx;
        ctx->num_cases = 0;

        if (d <= 4) {
            ctx->cases = this_proc->inline_select_cases;
            ctx->cases_inline = 1;
        } else {
            ctx->cases = TV_MALLOC(d * sizeof(tv_select_case));
            ctx->cases_inline = 0;
        }
        ctx->token = tv_select_token_alloc();
        ctx->token->result_reg = a;
        atomic_store_explicit(&ctx->token->refcount, 1, memory_order_relaxed);
        ctx->armed = 1;

        ASSERT_WREG(a);
        R[a].ptr = (uintptr_t)ctx;

    } NEXT;

    TARGET(SELECT_ADD_SEND): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_select_ctx* ctx = (tv_select_ctx*)R[a].ptr;
        tv_select_case* sc = &ctx->cases[ctx->num_cases++];
        sc->channel = (tv_channel*)R[b].ptr;
        sc->is_send = 1;
        TV_DBG_HOT("[DBG][op] SELECT_ADD_SEND pid=%u ch=%p case=%u\n",
                ((tv_process*)core->owner_process)->pid, (void*)sc->channel, ctx->num_cases - 1);
        sc->value = R[c];
        sc->export_handle = 0;
        sc->dest_reg = 0;
        sc->nb = 0;
    } NEXT;

    TARGET(SELECT_ADD_RECV): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_select_ctx* ctx = (tv_select_ctx*)R[a].ptr;
        tv_select_case* sc = &ctx->cases[ctx->num_cases++];
        sc->channel = (tv_channel*)R[b].ptr;
        sc->is_send = 0;
        TV_DBG_HOT("[DBG][op] SELECT_ADD_RECV pid=%u ch=%p case=%u dest=%u\n",
                ((tv_process*)core->owner_process)->pid, (void*)sc->channel, ctx->num_cases - 1, c);
        sc->value.u64 = 0;
        sc->export_handle = 0;
        sc->dest_reg = c;
        sc->nb = 0;
    } NEXT;

    TARGET(SELECT_WAIT): {
        uint8_t a = bc_a(inst);
        tv_select_ctx* ctx = (tv_select_ctx*)R[a].ptr;
        tv_process* this_proc = (tv_process*)core->owner_process;
        TV_DBG_HOT("[DBG][op] SELECT_WAIT pid=%u num_cases=%u has_default=%d\n",
                this_proc->pid, ctx->num_cases, (int)(bc_d(inst) & 1));
        for (uint32_t _di = 0; _di < ctx->num_cases; _di++) {
            tv_select_case* _dc = &ctx->cases[_di];
            TV_DBG_HOT("[DBG][select-detail] pre-call pid=%u case=%u ch=%p is_send=%d count=%zu cap=%zu closed=%d\n",
                    this_proc->pid, _di, (void*)_dc->channel, _dc->is_send,
                    (atomic_load_explicit(&_dc->channel->tail, memory_order_relaxed) -
                     atomic_load_explicit(&_dc->channel->head, memory_order_relaxed)),
                    _dc->channel->capacity,
                    _dc->channel->closed);
        }

        core->resume_pc = pc;
        core->select_resume_ctx = ctx;
        tv_ps_set_token(&this_proc->packed_state, (uintptr_t)ctx->token);
        int has_default = bc_d(inst) & 1;
        int result = tv_select_wait(ctx, this_proc, has_default);

        if (result == TV_SELECT_BLOCKED) {
            /* The resuming worker may already have finished this process. */
            TV_SELECT_COUNT(dbg_select_wait_blocked);
            return TV_BLOCKED;
        }

        if (result == TV_SELECT_KILLED) {
            core->select_resume_ctx = NULL;
            tv_select_sweep_attempt(ctx, this_proc, ctx->token,
                                    (tv_runtime*)core->runtime);
            tv_ps_set_token(&this_proc->packed_state, 0);
            {
                int32_t kw = atomic_load(&ctx->token->winner);
                if (kw >= 0 && kw < (int32_t)ctx->num_cases
                    && !SELECT_IS_SEND_DIR(ctx->cases[kw].is_send)) {
                    tv_select_deliver_pending(ctx->token, this_proc);
                }
                tv_select_cleanup_roots(ctx, this_proc, kw);
            }
            tv_select_token_release(ctx->token);
            ctx->armed = 0;

            core->resume_pc = NULL;
            if (!ctx->cases_inline) TV_FREE(ctx->cases);
            return TV_RUN_ERROR;
        }

        core->select_resume_ctx = NULL;
        TV_DBG_HOT("[DBG][op] SELECT_WAIT NON_BLOCKED pid=%u result=%d\n",
                this_proc->pid, result);
        TV_SELECT_COUNT(dbg_select_wait_nonblocked);

        tv_ps_set_token(&this_proc->packed_state, 0);

        core->resume_pc = NULL;
        ctx->armed = 0;

        if (!ctx->cases_inline) TV_FREE(ctx->cases);
    } NEXT;


    TARGET(FFI_CLOSE): {
    } NEXT;


    L_illegal_access: {
        tv_set_null_deref_error(core, pc);
        return -1;
    }

    TARGET(THROW): {
        tv_op_throw(core, (void*)R[bc_a(inst)].ptr, bc_b(inst));
        return -1;
    }

    TARGET(EXIT): {
        uint8_t a = bc_a(inst);
        fflush(stdout);
        tv_process* p = (tv_process*)core->owner_process;
        if (p && p->parent) {
            atomic_store_explicit(&p->exit_status, (uint8_t)R[a].u64, memory_order_relaxed);
            p->error_code = TV_ERR_LINK_CASCADE;
            return -1;
        }
        if (p) {
            p->result_is_ptr = 0;
            p->result.u64 = R[a].u64;
            tv_regfile* rf = core->active_regfile;
            p->result_is_null = (rf->null_bits && TV_NB_GET(rf, BI + a)) ? 1 : 0;
        }
        return TV_RUN_OK;
    }


    TARGET(ARRAY_SET_PTR_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        ARR_BOUNDS(arr, R[b].u64);
        TV_SAN_WRITE(arr, "an array element");
        TV_REF_STORE(arr, &((uintptr_t*)arr->data)[R[b].u64], R[c].u64, ((uintptr_t*)arr->data)[R[b].u64] = R[c].ptr);
    } NEXT;

    TARGET(ARRAY_SET_PTR_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        ARR_BOUNDS(arr, b);
        TV_SAN_WRITE(arr, "an array element");
        TV_REF_STORE(arr, &((uintptr_t*)arr->data)[b], R[c].u64, ((uintptr_t*)arr->data)[b] = R[c].ptr);
    } NEXT;

    TARGET(STRUCT_SET_PTR_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        TV_SAN_WRITE(s, "a struct field");
        TV_REF_STORE(s, &s->data[R[c].u64], R[a].u64, s->data[R[c].u64] = R[a].u64);
    } NEXT;

    TARGET(STRUCT_SET_PTR_RI): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        TV_SAN_WRITE(s, "a struct field");
        TV_REF_STORE(s, &s->data[c], R[a].u64, s->data[c] = R[a].u64);
    } NEXT;


    TARGET(REACTOR_WAIT): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        int fd = (int)R[a].i64;

        if (!core->runtime || !core->current_worker) {
            fprintf(stderr, "typev: REACTOR_WAIT requires runtime mode\n");
            return TV_RUN_ERROR;
        }

        tv_check_pending_adoption(core);
        core->resume_pc = pc;

        tv_process* proc = (tv_process*)core->owner_process;
        struct tv_worker* w = (struct tv_worker*)core->current_worker;

        proc->core.io_req.result_type = TV_IO_RES_NONE;
        proc->core.io_req.status_type = TV_IO_RES_NONE;
        tv_io_request poll_req = {0};
        poll_req.op = (c == 0) ? TV_IO_OP_POLL_READ : TV_IO_OP_POLL_WRITE;
        poll_req.fd = fd;
        poll_req.result_type = TV_IO_RES_NONE;
        poll_req.status_type = 0xFF;
        poll_req.fd_kind = TV_FD_SOCKET;

        int rc = tv_io_submit(w, proc, &poll_req);
        if (rc < 0) {
            /* Every backend refuses a submit from a process already marked
               fatal, so -1 here can mean dying rather than ready. */
            if (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)
                return TV_RUN_ERROR;
            ASSERT_WREG(b);
            R[b].i32 = 1;
        } else {
            return TV_BLOCKED;
        }
    } NEXT;


    TARGET(CHAN_CH_PREFIX): {
        uint8_t prefix_mode = bc_a(inst);
        uint32_t next_inst = *pc++;
        uint8_t  next_op   = bc_op(next_inst);
        uint8_t  a_        = bc_a(next_inst);
        uint8_t  b_        = bc_b(next_inst);
        uint8_t  c_        = bc_c(next_inst);

        tv_process* this_proc = (tv_process*)core->owner_process;

        switch (next_op) {

        case CHAN_SEND: {
            tv_channel* transport = (tv_channel*)R[a_].ptr;
            tv_reg val = R[c_];

            uint32_t export_handle = TV_EXPORT_HANDLE_NONE;
            uint32_t nb = 0;
            if (prefix_mode == 0) {
                tv_channel* sent_chan = (tv_channel*)val.ptr;
                atomic_fetch_add(&sent_chan->refcount, 1);
                export_handle = TV_EXPORT_HANDLE_CHAN;
            } else if (prefix_mode == 4) {
                nb = TV_CHAN_ARENA; core->arena_pending_msg = NULL;
            } else if (prefix_mode == 5) {           /* a lightweight message is copied into a packet; null stays a plain zero */
                if (val.ptr) {
                    void* packed = tv_value_pack(core, (void*)val.ptr);
                    if (!packed) { tv_set_message_copy_error(this_proc); return TV_RUN_ERROR; }
                    val.ptr = (uintptr_t)packed; nb = TV_CHAN_VALUE;
                }
            } else if (prefix_mode == 2) {
                nb = (NB && NB_GET(BI + c_)) ? TV_CHAN_NB_NULL : TV_CHAN_NB_PRESENT;
            } else if (prefix_mode == 3) {
                void* image = tv_closure_image_make((tv_closure*)val.ptr);
                if (image) { val.ptr = (uintptr_t)image; nb = TV_CHAN_IMAGE; }
                else export_handle = tv_export_alloc(&this_proc->export_table, (void*)val.ptr);
            } else {
                goto chan_prefix_bad_mode;
            }

            core->resume_pc = pc;

            int status = tv_channel_send_nb(transport, this_proc, val,
                                            export_handle, b_, nb);

            if (status == TV_CHAN_BLOCKED) {
                return TV_BLOCKED;
            }
            if (status == TV_CHAN_KILLED) {
                if (prefix_mode == 0) {
                    atomic_fetch_sub(&((tv_channel*)val.ptr)->refcount, 1);
                } else if (export_handle != TV_EXPORT_HANDLE_NONE) {
                    tv_export_clear(&this_proc->export_table, export_handle);
                } else if ((nb == TV_CHAN_ARENA || nb == TV_CHAN_VALUE)) {
                    tv_message_drop((void*)val.ptr);
                } else if (nb == TV_CHAN_IMAGE) {     /* refused before the node was queued */
                    tv_closure_image_free((void*)val.ptr);
                }
                if (this_proc->error_code == TV_ERR_NONE) this_proc->error_code = TV_ERR_LINK_CASCADE;
                return TV_RUN_ERROR;
            }
            if (status == TV_CHAN_CLOSED) {
                if (prefix_mode == 0) {
                    atomic_fetch_sub(&((tv_channel*)val.ptr)->refcount, 1);
                }
            }
            ASSERT_WREG(b_);
            R[b_].u64 = (uint64_t)(uint32_t)status;

            core->resume_pc = NULL;
            break;
        }

        case CHAN_RECV: {
            tv_channel* transport = (tv_channel*)R[b_].ptr;

            core->resume_pc = pc;
            int status = tv_channel_recv(transport, this_proc, a_, c_);

            if (status == TV_CHAN_BLOCKED) {
                return TV_BLOCKED;
            }
            if (status == TV_CHAN_KILLED) {
                if (this_proc->error_code == TV_ERR_NONE) this_proc->error_code = TV_ERR_LINK_CASCADE;
                return TV_RUN_ERROR;
            }

            if (status == TV_CHAN_OK) {
            }

            ASSERT_WREG(c_);
            R[c_].u64 = (uint64_t)(uint32_t)status;

            core->resume_pc = NULL;
            break;
        }

        case CHAN_TRY_SEND: {
            tv_channel* transport = (tv_channel*)R[a_].ptr;
            tv_reg val = R[b_];

            if (!transport) {
                fprintf(stderr, "FATAL: CHAN_CH_PREFIX/CHAN_TRY_SEND: NULL channel handle (typec invariant violated)\n");
                abort();
            }

            uint32_t export_handle = TV_EXPORT_HANDLE_NONE;
            uint32_t nb = 0;
            if (prefix_mode == 0) {
                tv_channel* sent_chan = (tv_channel*)val.ptr;
                atomic_fetch_add(&sent_chan->refcount, 1);
                export_handle = TV_EXPORT_HANDLE_CHAN;
            } else if (prefix_mode == 5) {
                if (val.ptr) {
                    void* packed = tv_value_pack(core, (void*)val.ptr);
                    if (!packed) { tv_set_message_copy_error(this_proc); return TV_RUN_ERROR; }
                    val.ptr = (uintptr_t)packed; nb = TV_CHAN_VALUE;
                }
            } else if (prefix_mode == 2) {
                nb = (NB && NB_GET(BI + b_)) ? TV_CHAN_NB_NULL : TV_CHAN_NB_PRESENT;
            } else if (prefix_mode == 3) {
                void* image = tv_closure_image_make((tv_closure*)val.ptr);
                if (image) { val.ptr = (uintptr_t)image; nb = TV_CHAN_IMAGE; }
                else export_handle = tv_export_alloc(&this_proc->export_table, (void*)val.ptr);
            } else {
                goto chan_prefix_bad_mode;
            }

            chan_lock(transport);

            if (transport->closed) {
                chan_unlock(transport);
                if (prefix_mode == 0) {
                    atomic_fetch_sub(&((tv_channel*)val.ptr)->refcount, 1);
                } else if (export_handle != TV_EXPORT_HANDLE_NONE) {
                    tv_export_clear(&this_proc->export_table, export_handle);
                } else if (nb == TV_CHAN_VALUE) {
                    tv_message_drop((void*)val.ptr);
                } else if (nb == TV_CHAN_IMAGE) {
                    tv_closure_image_free((void*)val.ptr);
                }
                R[c_].u64 = (uint64_t)TV_CHAN_CLOSED;

                break;
            }

            tv_process* woken = NULL;
            int rc = tv_channel_send_locked_nb(transport, this_proc, val,
                                               export_handle, &woken, nb);
            chan_unlock(transport);

            if (rc == TV_CHAN_FULL) {
                if (prefix_mode == 0) {
                    atomic_fetch_sub(&((tv_channel*)val.ptr)->refcount, 1);
                } else if (export_handle != TV_EXPORT_HANDLE_NONE) {
                    tv_export_clear(&this_proc->export_table, export_handle);
                } else if (nb == TV_CHAN_VALUE) {
                    tv_message_drop((void*)val.ptr);
                } else if (nb == TV_CHAN_IMAGE) {
                    tv_closure_image_free((void*)val.ptr);
                }
            }

            R[c_].u64 = (uint64_t)(uint32_t)rc;


            if (woken) {
                tv_worker* w = (tv_worker*)core->current_worker;
                if (w) {
                    if (tv_scheduler_handoff_local(w, woken))
                        tv_scheduler_notify_work(w->scheduler);
                } else {
                    tv_scheduler_submit(woken->core.scheduler, woken);
                }
            }
            break;
        }

        case CHAN_TRY_RECV: {
            tv_channel* transport = (tv_channel*)R[b_].ptr;

            if (!transport) {
                fprintf(stderr, "FATAL: CHAN_CH_PREFIX/CHAN_TRY_RECV: NULL channel handle (typec invariant violated)\n");
                abort();
            }

            if (transport->mb) {                       /* a mailbox's messages are in its ring */
                int mst = tv_mb_try_take(transport, (tv_process*)core->owner_process, a_);
                if (mst == TV_CHAN_KILLED) return TV_RUN_ERROR;
                R[c_].u64 = (uint64_t)mst;
                goto prefixed_try_recv_done;
            }

            chan_lock(transport);

            size_t h = atomic_load_explicit(&transport->head, memory_order_relaxed);
            size_t t = atomic_load_explicit(&transport->tail, memory_order_relaxed);

            if (transport->closed && t == h) {
                chan_unlock(transport);
                R[c_].u64 = (uint64_t)TV_CHAN_CLOSED;

                break;
            }

            if (t > h) {
                tv_channel_slot* slot = &transport->buffer[h & transport->mask];
                ASSERT_WREG(a_);
                R[a_] = slot->value;
                tv_chan_nb_deliver(core, a_, slot->export_handle, slot->sender_pid);

                if (slot->export_handle == TV_EXPORT_HANDLE_CHAN) {
                    tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)slot->value.ptr);
                } else if (slot->export_handle) {
                    tv_foreign_ref_add_lease(this_proc, (void*)slot->value.ptr,
                        slot->sender_pid, slot->export_handle,
                        slot->export_generation, slot->export_control);
                    tv_pid_ref_dec((tv_runtime*)core->runtime, slot->sender_pid);
                }

                atomic_store_explicit(&transport->head, h + 1, memory_order_relaxed);

                tv_process* woken = NULL;
                while (transport->senders.head) {
                    tv_wait_node* snode = wq_pop(&transport->senders);
                    if (!snode) break;

                    if (snode->select_token) {
                        tv_reg saved_value = snode->value;
                        uint32_t saved_export_handle = snode->export_handle;
                        uint32_t saved_sender_pid = snode->sender_pid;
                        uint32_t saved_export_generation = snode->export_generation;
                        tv_export_control* saved_export_control = snode->export_control;
                        tv_process* sel_woken = NULL;
                        if (chan_try_claim_select(snode, transport, &sel_woken)) {
                            continue;
                        }
                        size_t bt = atomic_load_explicit(&transport->tail,
                                                         memory_order_relaxed);
                        tv_channel_slot* dest = &transport->buffer[bt & transport->mask];
                        dest->value = saved_value;
                        dest->export_handle = saved_export_handle;
                        dest->sender_pid = saved_sender_pid;
                        dest->export_generation = saved_export_generation;
                        dest->export_control = saved_export_control;
                        atomic_store_explicit(&transport->tail, bt + 1,
                                              memory_order_relaxed);
                        woken = sel_woken;
                    } else {
                        size_t bt = atomic_load_explicit(&transport->tail,
                                                         memory_order_relaxed);
                        tv_channel_slot* dest = &transport->buffer[bt & transport->mask];
                        dest->value = snode->value;
                        dest->export_handle = snode->export_handle;
                        dest->sender_pid = snode->sender_pid;
                        dest->export_generation = snode->export_generation;
                        dest->export_control = snode->export_control;
                        atomic_store_explicit(&transport->tail, bt + 1,
                                              memory_order_relaxed);

                        {
                        bool sn_ok = tv_ps_wake(&snode->process->packed_state, TV_PROC_WAITING_CHAN);
                        if (sn_ok) {
                            snode->process->core.base[snode->status_reg].u64 = TV_CHAN_OK;
                            woken = snode->process;
                        }
                        }
                        tv_wait_node_consume(snode);
                    }
                    break;
                }

                chan_unlock(transport);
                R[c_].u64 = (uint64_t)TV_CHAN_OK;


                if (woken) {
                    tv_worker* w = (tv_worker*)core->current_worker;
                    if (w) {
                        if (tv_scheduler_handoff_local(w, woken))
                            tv_scheduler_notify_work(w->scheduler);
                    } else {
                        tv_scheduler_submit(woken->core.scheduler, woken);
                    }
                }
                break;
            }

            {
                tv_process* woken = NULL;
                while (transport->senders.head) {
                    tv_wait_node* snode = wq_pop(&transport->senders);
                    if (!snode) break;

                    if (snode->select_token) {
                        tv_reg saved_value = snode->value;
                        uint32_t saved_export_handle = snode->export_handle;
                        uint32_t saved_sender_pid = snode->sender_pid;
                        tv_process* sel_woken = NULL;
                        uint32_t saved_export_generation = snode->export_generation;
                        tv_export_control* saved_export_control = snode->export_control;
                        if (chan_try_claim_select(snode, transport, &sel_woken)) {
                            continue;
                        }
                        R[a_] = saved_value;
                        tv_chan_nb_deliver(core, a_, saved_export_handle, saved_sender_pid);
                        if (saved_export_handle == TV_EXPORT_HANDLE_CHAN) {
                            tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)saved_value.ptr);
                        } else if (saved_export_handle) {
                            tv_foreign_ref_add_lease(this_proc, (void*)saved_value.ptr,
                                saved_sender_pid, saved_export_handle,
                                saved_export_generation, saved_export_control);
                            tv_pid_ref_dec((tv_runtime*)core->runtime, saved_sender_pid);
                        }
                        woken = sel_woken;
                        chan_unlock(transport);

                        if (woken) {
                            tv_worker* w = (tv_worker*)core->current_worker;
                            if (w) {
                                if (tv_scheduler_handoff_local(w, woken))
                                    tv_scheduler_notify_work(w->scheduler);
                            } else {
                                tv_scheduler_submit(woken->core.scheduler, woken);
                            }
                        }

                        R[c_].u64 = (uint64_t)TV_CHAN_OK;
                        goto prefixed_try_recv_done;
                    }

                    R[a_] = snode->value;
                    tv_chan_nb_deliver(core, a_, snode->export_handle, snode->sender_pid);
                    if (snode->export_handle == TV_EXPORT_HANDLE_CHAN) {
                        tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)snode->value.ptr);
                    } else if (snode->export_handle) {
                        tv_foreign_ref_add_lease(this_proc, (void*)snode->value.ptr,
                            snode->sender_pid, snode->export_handle,
                            snode->export_generation, snode->export_control);
                        tv_pid_ref_dec((tv_runtime*)core->runtime, snode->sender_pid);
                    }

                    {
                    bool sn_ok = tv_ps_wake(&snode->process->packed_state, TV_PROC_WAITING_CHAN);
                    if (sn_ok) {
                        snode->process->core.base[snode->status_reg].u64 = TV_CHAN_OK;
                        woken = snode->process;
                    }
                    }
                    tv_wait_node_consume(snode);
                    chan_unlock(transport);

                    if (woken) {
                        tv_worker* w = (tv_worker*)core->current_worker;
                        if (w) {
                            if (tv_scheduler_handoff_local(w, woken))
                                tv_scheduler_notify_work(w->scheduler);
                        } else {
                            tv_scheduler_submit(woken->core.scheduler, woken);
                        }
                    }

                    R[c_].u64 = (uint64_t)TV_CHAN_OK;
                    goto prefixed_try_recv_done;
                }
            }

            chan_unlock(transport);
            R[c_].u64 = (uint64_t)TV_CHAN_EMPTY;

        prefixed_try_recv_done:;
            break;
        }

        case SELECT_ADD_SEND: {
            tv_select_ctx* ctx = (tv_select_ctx*)R[a_].ptr;
            tv_select_case* sc = &ctx->cases[ctx->num_cases++];
            sc->channel = (tv_channel*)R[b_].ptr;
            tv_reg val = R[c_];
            sc->value = val;
            sc->dest_reg = 0;
            sc->nb = 0;
            sc->is_send = SELECT_OP_SEND;
            sc->export_handle = TV_EXPORT_HANDLE_NONE;
            if (prefix_mode == 0) {
                sc->is_send = SELECT_OP_SEND_CH;
                sc->export_handle = TV_EXPORT_HANDLE_CHAN;
                atomic_fetch_add(&((tv_channel*)val.ptr)->refcount, 1);
            } else if (prefix_mode == 2) {
                sc->nb = (NB && NB_GET(BI + c_)) ? TV_CHAN_NB_NULL : TV_CHAN_NB_PRESENT;
            } else if (prefix_mode == 5) {           /* the case owns the packet until it wins (tv_select_cleanup_roots) */
                if (val.ptr) {
                    void* packed = tv_value_pack(core, (void*)val.ptr);
                    if (!packed) {
                        tv_set_message_copy_error(this_proc);
                        tv_select_abandon(ctx, this_proc);
                        return TV_RUN_ERROR;
                    }
                    sc->value.ptr = (uintptr_t)packed; sc->nb = TV_CHAN_VALUE;
                }
            } else {
                tv_select_abandon(ctx, this_proc);
                goto chan_prefix_bad_mode;
            }
            break;
        }

        case SELECT_ADD_RECV: {
            tv_select_ctx* ctx = (tv_select_ctx*)R[a_].ptr;
            tv_select_case* sc = &ctx->cases[ctx->num_cases++];
            sc->channel = (tv_channel*)R[b_].ptr;
            sc->is_send = SELECT_OP_RECV;
            sc->value.u64 = 0;
            sc->export_handle = 0;
            sc->dest_reg = c_;
            sc->nb = 0;
            break;
        }

        default:
            fprintf(stderr, "typev: CHAN_CH_PREFIX followed by invalid opcode %u at pc=%ld\n",
                    next_op, tv_pc_offset(core, pc) - 2);
            return -1;
        }
        if (0) {
        chan_prefix_bad_mode:
            fprintf(stderr, "typev: CHAN_CH_PREFIX mode %u is not a message form for opcode %u at pc=%ld\n",
                    prefix_mode, next_op, tv_pc_offset(core, pc) - 2);
            return TV_RUN_ERROR;
        }
    } NEXT;


    TARGET(FFI_CALL_D): {
        uint8_t  a = bc_a(inst);
        uint16_t d = bc_d(inst);
        core->gc_saved_pc = pc - 1;

        if (__builtin_expect(d >= prog->ffi_table_count, 0)) {
            fprintf(stderr, "typev: FFI table index %u out of range (%u)\n",
                    d, prog->ffi_table_count);
            return TV_RUN_ERROR;
        }

        tv_ffi_entry* e = &prog->ffi_table[d];

        uint8_t window = e->nargs > e->nrets ? e->nargs : e->nrets;
        if (__builtin_expect((uint16_t)a + window > 256, 0)) {
            fprintf(stderr, "typev: FFI register window overflow: A=%u, window=%u\n",
                    a, window);
            return TV_RUN_ERROR;
        }

        for (uint8_t i = e->nargs; i < e->nrets; i++) {
            uint8_t r = a + i;
            R[r].u64 = 0;
        }

        core->ffi_base = a;

        if (__builtin_expect(!e->fn, 0)) {
            fprintf(stderr, "typev: FFI_CALL_D: unresolved function at ffi_table[%u]\n", d);
            return TV_RUN_ERROR;
        }

        if (__builtin_expect(e->flags & TVFFI_SIG_FLAG_BLOCKING, 0)) {
            if (core->runtime) {
                tv_runtime* rt = (tv_runtime*)core->runtime;
                if (rt->io_pool) {
                    tv_check_pending_adoption(core);
                    core->resume_pc = pc;
                    tv_process* proc = (tv_process*)core->owner_process;
                    if (!tv_ps_park(&proc->packed_state, TV_PROC_WAITING_IO))
                        return tv_kill_exit(proc);
                    if (tv_io_pool_submit(rt->io_pool, proc, e->fn) == 0)
                        return TV_BLOCKED;
                    tv_ps_unpark_self(&proc->packed_state, TV_PROC_RUNNING);
                }
            }
        }

        e->fn(core, &R[a]);

        if (__builtin_expect(core->io_request_pending, 0)) {
            uint8_t raised = core->io_request_pending;
            core->io_request_pending = 0;
            if (raised == TV_FFI_FAILED) return TV_RUN_ERROR;
            if (!core->runtime || !core->current_worker) {
                fprintf(stderr, "typev: io_request_pending but no runtime/worker\n");
                return TV_RUN_ERROR;
            }
            tv_check_pending_adoption(core);

            if (core->io_req.fd_kind == TV_FD_FILE) {
                tv_process* ip = (tv_process*)core->owner_process;
                struct tv_worker* iw = (struct tv_worker*)core->current_worker;
                int64_t ib = atomic_load_explicit(&iw->local_deque.bottom, memory_order_relaxed);
                int64_t it = atomic_load_explicit(&iw->local_deque.top, memory_order_relaxed);
                if (ib <= it &&
                    !(ps_kill_flags(tv_ps_load(&ip->packed_state)) & TV_KILL_FATAL)) {
                    ssize_t result;
                    switch (core->io_req.op) {
                        case TV_IO_OP_READ:
                            result = tv_pread(core->io_req.fd, core->io_req.buf,
                                           core->io_req.len, core->io_req.offset);
                            break;
                        case TV_IO_OP_WRITE:
                            result = tv_pwrite(core->io_req.fd, core->io_req.buf,
                                            core->io_req.len, core->io_req.offset);
                            break;
                        case TV_IO_OP_FSYNC:
                            result = tv_fsync(core->io_req.fd);
                            break;
                        default:
                            goto ffi_d_io_pool_path;
                    }
                    if (result < 0)
                        result = -(ssize_t)errno;
                    if (core->io_req.result_type == TV_IO_RES_I32) {
                        ASSERT_WREG(a);
                        R[a].i64 = (int64_t)(int32_t)result;
                    } else if (core->io_req.result_type == TV_IO_RES_I64) {
                        R[a].i64 = (int64_t)result;
                    }
                    goto ffi_d_done;
                }
            }
ffi_d_io_pool_path:

#if TV_IO_COMPLETION_BASED
            core->resume_pc = pc;
#else
            if (core->io_req.fd_kind == TV_FD_FILE ||
                core->io_req.fd_kind == TV_FD_TIMER) {
                core->resume_pc = pc;
                core->io_req.retry = 0;
            } else {
                core->resume_pc = pc - 1;
                core->io_req.retry = 1;
            }
#endif
            tv_process* proc = (tv_process*)core->owner_process;
            struct tv_worker* w = (struct tv_worker*)core->current_worker;
            int rc = tv_io_submit(w, proc, &core->io_req);
            if (rc < 0) {
                if (!(ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)) {
                    if (tv_io_refused_result(core, &R[a], e->nrets, core->resume_pc == pc - 1)) pc = pc - 1;
                    core->resume_pc = NULL;
                    goto ffi_d_done;
                }
                return TV_RUN_ERROR;
            }
            return TV_BLOCKED;
        }

ffi_d_done:;
    } NEXT;



    TARGET(FS_CALL): {
        uint8_t  dest = bc_a(inst);
        uint16_t d    = bc_d(inst);
        uint32_t func_idx = core->const_base[-(int32_t)d];
        tv_loaded_function* fn = &prog->functions[func_idx];

        tv_regfile* rf = core->active_regfile;
        uint32_t base = BI;
        uint8_t  mr   = core->current_max_reg;

        rf->regs[base + mr + 1].u64 = (uint64_t)pc;
        uint8_t* meta = (uint8_t*)&rf->regs[base + mr + 2].u64;
        rf->regs[base + mr + 2].u64 = 0;
        meta[FRAME_META_DEST] = dest;
        meta[FRAME_META_MR]   = mr;
        meta[FRAME_META_TYPE] = FRAME_TYPE_CALL;
        memcpy(&meta[FRAME_META_FUNC_IDX], &core->current_func_idx, sizeof(uint16_t));
        uint32_t new_base = base + FRAME_STRIDE(mr);

        if (__builtin_expect(new_base + fn->framesize > rf->capacity, 0)) {
            int err = tv_regfile_grow(rf, new_base + fn->framesize);
            if (err != TV_OK) { tv_set_grow_error(core, pc, err); return TV_RUN_ERROR; }
        }

        uint8_t callee_max_reg = fn->max_reg;

        core->current_max_reg  = callee_max_reg;
        core->current_func_idx = (uint16_t)func_idx;
        core->base             = &rf->regs[new_base];
        core->const_base       = TV_FN_KBASE(prog, fn);
        pc = (uint32_t*)fn->base;
        R  = core->base;
        BNT_REFRESH();
    } NEXT;

    TARGET(FS_CALL_R): {
        uint8_t dest = bc_a(inst);
        uint8_t b    = bc_b(inst);
        uint32_t func_idx = R[b].u64;

        if (__builtin_expect(func_idx >= prog->num_functions, 0))
            return TV_RUN_ERROR;

        tv_loaded_function* fn = &prog->functions[func_idx];


        tv_regfile* rf = core->active_regfile;
        uint32_t base = BI;
        uint8_t  mr   = core->current_max_reg;

        rf->regs[base + mr + 1].u64 = (uint64_t)pc;
        uint8_t* meta_r = (uint8_t*)&rf->regs[base + mr + 2].u64;
        rf->regs[base + mr + 2].u64 = 0;
        meta_r[FRAME_META_DEST] = dest;
        meta_r[FRAME_META_MR]   = mr;
        meta_r[FRAME_META_TYPE] = FRAME_TYPE_CALL_R;
        memcpy(&meta_r[FRAME_META_FUNC_IDX], &core->current_func_idx, sizeof(uint16_t));

        uint32_t new_base = base + FRAME_STRIDE(mr);
        if (__builtin_expect(new_base + fn->framesize > rf->capacity, 0)) {
            int err = tv_regfile_grow(rf, new_base + fn->framesize);
            if (err != TV_OK) { tv_set_grow_error(core, pc, err); return TV_RUN_ERROR; }
        }

        core->current_max_reg  = fn->max_reg;
        core->current_func_idx = (uint16_t)func_idx;
        core->base             = &rf->regs[new_base];
        core->const_base       = TV_FN_KBASE(prog, fn);
        pc = (uint32_t*)fn->base;
        R  = core->base;
        BNT_REFRESH();
    } NEXT;

    TARGET(FS_CALL_CL): {
        uint8_t dest = bc_a(inst);
        uint8_t b    = bc_b(inst);
#ifdef TV_DEBUG
        assert(((tv_obj_header*)R[b].ptr)->type == TV_OBJ_CLOSURE && "FS_CALL_CL: not a closure");
#endif
        tv_closure* cl = (tv_closure*)R[b].ptr;
        if (TV_UNLIKELY(!cl)) goto L_illegal_access;
        uint32_t func_idx = cl->func_index;

#ifdef TV_DEBUG
        assert(func_idx < prog->num_functions);
#endif

        tv_loaded_function* fn = &prog->functions[func_idx];


        tv_regfile* rf = core->active_regfile;
        uint32_t base = BI;
        uint8_t  mr   = core->current_max_reg;

        rf->regs[base + mr + 1].u64 = (uint64_t)pc;
        uint8_t* meta_cl = (uint8_t*)&rf->regs[base + mr + 2].u64;
        rf->regs[base + mr + 2].u64 = 0;
        meta_cl[FRAME_META_DEST] = dest;
        meta_cl[FRAME_META_MR]   = mr;
        meta_cl[FRAME_META_TYPE] = FRAME_TYPE_CLOSURE;
        memcpy(&meta_cl[FRAME_META_FUNC_IDX], &core->current_func_idx, sizeof(uint16_t));

        uint32_t new_base = base + FRAME_STRIDE(mr);
        if (__builtin_expect(new_base + fn->framesize > rf->capacity, 0)) {
            int err = tv_regfile_grow(rf, new_base + fn->framesize);
            if (err != TV_OK) { tv_set_grow_error(core, pc, err); return TV_RUN_ERROR; }
        }

        for (uint8_t i = 0; i < cl->envsize; i++) {
            rf->regs[new_base + cl->offset + i] = cl->ups[i];
        }

        core->current_max_reg  = fn->max_reg;
        core->current_func_idx = (uint16_t)func_idx;
        core->base             = &rf->regs[new_base];
        core->const_base       = TV_FN_KBASE(prog, fn);
        pc = (uint32_t*)fn->base;
        R  = core->base;
        BNT_REFRESH();

        if (NB && cl->envsize > 0) {
            for (uint8_t i = 0; i < cl->envsize; i++) {
                uint32_t abs_slot = new_base + cl->offset + i;
                if ((cl->upbm[i >> 3] >> (i & 7)) & 1) {
                    NB_SET(abs_slot);
                } else {
                    NB_CLR(abs_slot);
                }
            }
        }
    } NEXT;

    TARGET(FS_RET): {
        uint8_t  rbase    = bc_a(inst);
        uint16_t raw_d    = bc_d(inst);
        uint16_t nresults = raw_d & 0x7FFF;
        uint8_t  ret_is_ptr = raw_d >> 15;

        tv_regfile* rf = core->active_regfile;
        uint32_t base = BI;

        if (__builtin_expect(base == 0, 0)) {
            tv_process* p = (tv_process*)core->owner_process;
            if (p && nresults > 0) {
                p->result.u64 = R[rbase].u64;
                p->result_is_ptr = ret_is_ptr;
                if (ret_is_ptr)
                    p->features |= TV_FEAT_RESULT_IS_PTR;
            }
            return TV_RUN_OK;
        }

        uint32_t callee_base = base;

        uint64_t saved_pc_val = rf->regs[base - 2].u64;
        uint8_t*  meta_ret    = (uint8_t*)&rf->regs[base - 1].u64;

        uint8_t  dest_reg    = meta_ret[FRAME_META_DEST];
        uint8_t  caller_mr   = meta_ret[FRAME_META_MR];
        uint16_t caller_func;
        memcpy(&caller_func, &meta_ret[FRAME_META_FUNC_IDX], sizeof(uint16_t));

        uint32_t caller_base = base - FRAME_STRIDE(caller_mr);

        core->current_max_reg  = caller_mr;
        core->current_func_idx = caller_func;
        core->base             = &rf->regs[caller_base];
        core->const_base       = TV_FN_KBASE(prog, &prog->functions[caller_func]);
        pc = (uint32_t*)(uintptr_t)saved_pc_val;
        R  = core->base;
#ifdef TV_CRASH_TRACE
        if (caller_func < prog->num_functions) {
            tv_loaded_function* cfn = &prog->functions[caller_func];
            if (pc < cfn->base || pc >= cfn->base + cfn->code_size) {
                static int _brt = 0;
                if (_brt++ < 20) {
                    int land = -1;
                    for (unsigned i = 0; i < prog->num_functions; i++) {
                        if (pc >= prog->functions[i].base && pc < prog->functions[i].base + prog->functions[i].code_size) { land = (int)i; break; }
                    }
                    fprintf(stderr, "BADRET2 caller=%u saved_pc=0x%lx lands_in_func=%d caller_off=%ld base=%u callee_base=%u callee_mr=%u\n",
                        caller_func, (unsigned long)saved_pc_val, land,
                        (long)(pc - cfn->base), base, callee_base, (unsigned)core->current_max_reg);
                    fflush(stderr);
                }
            }
        }
#endif
        BNT_REFRESH_BI();

#ifdef TV_DEBUG
        if (nresults > 0 && (uint16_t)dest_reg + (uint16_t)nresults - 1 > caller_mr) {
            fprintf(stderr, "RET dest_reg %u + nresults %u exceeds caller max_reg %u\n",
                    dest_reg, nresults, caller_mr);
            abort();
        }
#endif

        for (uint16_t i = 0; i < nresults; i++) {
            R[dest_reg + i] = rf->regs[callee_base + rbase + i];
        }

    } NEXT;

    TARGET(MOV_NULL): {
        uint8_t a = bc_a(inst);
        R[a].u64 = 0;
        ASSERT_BNT_NB();
        if (__builtin_expect(NB != NULL, 1)) {
            NB_SET(BI + a);
        }
        NEXT;
    }

    TARGET(CLR_NULL): {
        uint8_t a = bc_a(inst);
        ASSERT_BNT_NB();
        if (__builtin_expect(NB != NULL, 1)) {
            NB_CLR(BI + a);
        }
        NEXT;
    }

    TARGET(MOV_RR_N): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        R[a] = R[b];
        ASSERT_BNT_NB();
        if (__builtin_expect(NB != NULL, 1)) {
            uint32_t abs_a = BI + a;
            uint32_t abs_b = BI + b;
            if (NB_GET(abs_b)) {
                NB_SET(abs_a);
            } else {
                NB_CLR(abs_a);
            }
        }
        NEXT;
    }

    TARGET(IS_NULL): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        ASSERT_BNT_NB();
        R[a].u64 = (NB && NB_GET(BI + b)) ? 1 : 0;
        NEXT;
    }

    TARGET(IS_NOT_NULL): {
        uint8_t a = bc_a(inst);
        ASSERT_BNT_NB();
        if (!NB || !NB_GET(BI + a)) {
            pc++;
        }
        NEXT;
    }


    TARGET(STRUCT_GET_NB_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        R[a].u64 = s->data[c];
        ASSERT_BNT_NB();
        if (__builtin_expect(NB != NULL, 1)) {
            uint8_t* nullbm = tv_struct_nullbm(s);
            uint32_t abs_a = BI + a;
            if (nullbm[c / 8] & (1 << (c % 8))) {
                NB_SET(abs_a);
            } else {
                NB_CLR(abs_a);
            }
        }
        NEXT;
    }

    TARGET(STRUCT_SET_NB_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        TV_SAN_WRITE(s, "a struct field");
        s->data[c] = R[a].u64;
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect((s->ptrbm[c / 8] >> (c % 8)) & 1, 0)) {
            fprintf(stderr, "BNT VIOLATION: STRUCT_SET_NB_I on ptrbm field (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
        uint8_t* nullbm = tv_struct_nullbm(s);
        ASSERT_BNT_NB();
        if (NB && NB_GET(BI + a)) {
            nullbm[c / 8] |= (1 << (c % 8));
        } else {
            nullbm[c / 8] &= ~(1 << (c % 8));
        }
        NEXT;
    }

    TARGET(STRUCT_SET_NB_NN_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) goto L_illegal_access;
        TV_SAN_WRITE(s, "a struct field");
        s->data[c] = R[a].u64;
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect((s->ptrbm[c / 8] >> (c % 8)) & 1, 0)) {
            fprintf(stderr, "BNT VIOLATION: STRUCT_SET_NB_NN_I on ptrbm field (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
        uint8_t* nullbm = tv_struct_nullbm(s);
        nullbm[c / 8] &= ~(1 << (c % 8));
        NEXT;
    }

    TARGET(CLASS_GET_NB_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        if (c >= cls->nfields) { fprintf(stderr, "typev: CLASS_GET_NB_I field index %u out of bounds (%u fields)\n", c, cls->nfields); return -1; }
        memcpy(&R[a].u64, cls->data + cls->foffset[c], 8);
        ASSERT_BNT_NB();
        if (__builtin_expect(NB != NULL, 1)) {
            uint8_t* nullbm = tv_class_nullbm(cls);
            uint32_t abs_a = BI + a;
            if (nullbm[c / 8] & (1 << (c % 8))) {
                NB_SET(abs_a);
            } else {
                NB_CLR(abs_a);
            }
        }
        NEXT;
    }

    TARGET(CLASS_SET_NB_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        if (c >= cls->nfields) { fprintf(stderr, "typev: CLASS_SET_NB_I field index %u out of bounds (%u fields)\n", c, cls->nfields); return -1; }
        TV_SAN_WRITE(cls, "a class field");
        memcpy(cls->data + cls->foffset[c], &R[a].u64, 8);
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect((cls->ptrbm[c / 64] >> (c % 64)) & 1, 0)) {
            fprintf(stderr, "BNT VIOLATION: CLASS_SET_NB_I on ptrbm field (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
        uint8_t* nullbm = tv_class_nullbm(cls);
        ASSERT_BNT_NB();
        if (NB && NB_GET(BI + a)) {
            nullbm[c / 8] |= (1 << (c % 8));
        } else {
            nullbm[c / 8] &= ~(1 << (c % 8));
        }
        NEXT;
    }

    TARGET(CLASS_SET_NB_NN_I): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) goto L_illegal_access;
        if (c >= cls->nfields) { fprintf(stderr, "typev: CLASS_SET_NB_NN_I field index %u out of bounds (%u fields)\n", c, cls->nfields); return -1; }
        TV_SAN_WRITE(cls, "a class field");
        memcpy(cls->data + cls->foffset[c], &R[a].u64, 8);
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect((cls->ptrbm[c / 64] >> (c % 64)) & 1, 0)) {
            fprintf(stderr, "BNT VIOLATION: CLASS_SET_NB_NN_I on ptrbm field (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
        uint8_t* nullbm = tv_class_nullbm(cls);
        nullbm[c / 8] &= ~(1 << (c % 8));
        NEXT;
    }


    TARGET(ARRAY_GET_NB_R): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = R[c].u64;
        ARR_BOUNDS(arr, idx);
        ARR_LOAD(R[a], arr->data, idx, arr->esize);
        ASSERT_BNT_NB();
        if (NB && arr->nullbm) {
            uint32_t abs_a = BI + a;
            if (TV_ARR_NB_GET(arr, idx)) {
                NB_SET(abs_a);
            } else {
                NB_CLR(abs_a);
            }
        }
        NEXT;
    }

    TARGET(ARRAY_SET_NB_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = R[b].u64;
        ARR_BOUNDS(arr, idx);
        TV_SAN_WRITE(arr, "an array element");
        ARR_STORE(arr->data, idx, R[c], arr->esize);
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect(arr->isptr, 0)) {
            fprintf(stderr, "BNT VIOLATION: ARRAY_SET_NB_RR on isptr array (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
        ASSERT_BNT_NB();
        if (arr->nullbm) {
            if (NB && NB_GET(BI + c)) {
                TV_ARR_NB_SET(arr, idx);
            } else {
                TV_ARR_NB_CLR(arr, idx);
            }
        }
        NEXT;
    }

    TARGET(ARRAY_SET_NB_NN_RR): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) goto L_illegal_access;
        uint64_t idx = R[b].u64;
        ARR_BOUNDS(arr, idx);
        TV_SAN_WRITE(arr, "an array element");
        ARR_STORE(arr->data, idx, R[c], arr->esize);
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect(arr->isptr, 0)) {
            fprintf(stderr, "BNT VIOLATION: ARRAY_SET_NB_NN_RR on isptr array (pc=%p)\n", (void*)(pc - 1));
            abort();
        }
#endif
        if (arr->nullbm) {
            TV_ARR_NB_CLR(arr, idx);
        }
        NEXT;
    }


    TARGET(FS_RET_N): {
        uint8_t  rbase    = bc_a(inst);
        uint16_t raw_d    = bc_d(inst);
        uint16_t nresults = raw_d & 0x7FFF;
        uint8_t  ret_is_ptr = raw_d >> 15;

        ASSERT_BNT_NB();
        tv_regfile* rf = core->active_regfile;
        uint32_t base = BI;

        if (__builtin_expect(base == 0, 0)) {
            tv_process* p = (tv_process*)core->owner_process;
            if (p && nresults > 0) {
                p->result.u64 = R[rbase].u64;
                p->result_is_ptr = ret_is_ptr;
                if (ret_is_ptr)
                    p->features |= TV_FEAT_RESULT_IS_PTR;
                p->result_is_null = (NB && NB_GET(rbase)) ? 1 : 0;
            }
            return TV_RUN_OK;
        }

        uint32_t callee_base = base;

        uint64_t saved_pc_val = rf->regs[base - 2].u64;
        uint8_t*  meta_ret    = (uint8_t*)&rf->regs[base - 1].u64;

        uint8_t  dest_reg    = meta_ret[FRAME_META_DEST];
        uint8_t  caller_mr   = meta_ret[FRAME_META_MR];
        uint16_t caller_func;
        memcpy(&caller_func, &meta_ret[FRAME_META_FUNC_IDX], sizeof(uint16_t));

        uint32_t caller_base = base - FRAME_STRIDE(caller_mr);

        core->current_max_reg  = caller_mr;
        core->current_func_idx = caller_func;
        core->base             = &rf->regs[caller_base];
        core->const_base       = TV_FN_KBASE(prog, &prog->functions[caller_func]);
        pc = (uint32_t*)(uintptr_t)saved_pc_val;
        R  = core->base;
        BNT_REFRESH_BI();

#ifdef TV_DEBUG
        if (nresults > 0 && (uint16_t)dest_reg + (uint16_t)nresults - 1 > caller_mr) {
            fprintf(stderr, "RET dest_reg %u + nresults %u exceeds caller max_reg %u\n",
                    dest_reg, nresults, caller_mr);
            abort();
        }
#endif

        for (uint16_t i = 0; i < nresults; i++) {
            R[dest_reg + i] = rf->regs[callee_base + rbase + i];
        }

        if (NB) {
            for (uint16_t i = 0; i < nresults; i++) {
                uint32_t src_slot = callee_base + rbase + i;
                uint32_t dst_slot = caller_base + dest_reg + i;
                if (NB_GET(src_slot)) {
                    NB_SET(dst_slot);
                } else {
                    NB_CLR(dst_slot);
                }
            }
        }
    } NEXT;

    TARGET(TAILREC): {
        uint8_t  nargs    = bc_a(inst);
        uint16_t d        = bc_d(inst);
        uint32_t func_idx = core->const_base[-(int32_t)d];
        tv_loaded_function* fn = &prog->functions[func_idx];
        uint8_t  mr = core->current_max_reg;

        tv_reg* src = R + (mr + 3);
        for (uint8_t j = 0; j < nargs; j++) R[j] = src[j];

        core->const_base = TV_FN_KBASE(prog, fn);
        pc = (uint32_t*)fn->base;

        if (__builtin_expect(--core->safepoint_counter <= 0, 0)) {
            int action = tv_safepoint_slow(core);
            if (__builtin_expect(action == TV_PREEMPT, 0)) {
                core->resume_pc = pc;
                return TV_PREEMPT;
            }
            if (action == TV_RUN_ERROR) return TV_RUN_ERROR;
        }
    } NEXT;

    TARGET(PROC_SET_ARG_NB): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        uint8_t c = bc_c(inst);
        tv_process* child = (tv_process*)R[a].ptr;
        child->core.base[c] = R[b];
        ASSERT_BNT_NB();
        tv_regfile* child_rf = child->core.active_regfile;
        if (NB && child_rf->null_bits) {
            uint32_t src_slot = BI + b;
            uint32_t dst_slot = c;
            if (NB_GET(src_slot)) {
                TV_NB_SET(child_rf, dst_slot);
            } else {
                TV_NB_CLR(child_rf, dst_slot);
            }
        }
    } NEXT;

    TARGET(PROC_GET_RET_NB): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_proc_wrapper* w_ret = (tv_proc_wrapper*)R[b].ptr;
        ASSERT_WREG(a);
        R[a] = w_ret->result;
        ASSERT_BNT_NB();
        if (__builtin_expect(NB != NULL, 1)) {
            uint32_t abs_a = BI + a;
            if (w_ret->result_is_null) {
                NB_SET(abs_a);
            } else {
                NB_CLR(abs_a);
            }
        }
    } NEXT;

    TARGET(CORO_SET_ARG_NB): {
        uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        if (TV_UNLIKELY(!coro)) goto L_illegal_access;
        if (__builtin_expect(c > coro->current_max_reg, 0)) return TV_RUN_ERROR;
        TV_SAN_WRITE(coro, "a coroutine argument");
        coro->regfile.regs[c].u64 = R[b].u64;
        tv_gc_write_barrier_ptr(core->gc, coro, NULL);
        ASSERT_BNT_NB();
        if (NB && coro->regfile.null_bits) {
            uint32_t src_slot = BI + b;
            uint32_t dst_slot = c;
            if (NB_GET(src_slot)) {
                TV_NB_SET(&coro->regfile, dst_slot);
            } else {
                TV_NB_CLR(&coro->regfile, dst_slot);
            }
        }
    } NEXT;

    TARGET(CORO_GET_RET_NB): {
        uint8_t a = bc_a(inst);
        uint8_t b = bc_b(inst);
        tv_coroutine* coro = core->activeCoroutine;
        if (__builtin_expect(b > coro->current_max_reg, 0)) return TV_RUN_ERROR;
        uint8_t slot = (uint8_t)(coro->current_max_reg - b);
        ASSERT_WREG(a);
        R[a].u64 = coro->regfile.regs[slot].u64;
        ASSERT_BNT_NB();
        if (NB && coro->regfile.null_bits) {
            uint32_t src_slot = slot;
            uint32_t dst_slot = BI + a;
            if (TV_NB_GET(&coro->regfile, src_slot)) {
                NB_SET(dst_slot);
            } else {
                NB_CLR(dst_slot);
            }
        }
    } NEXT;

    TARGET(PREFIX_F): {
    } NEXT;

    L_CORRUPTION: {
        fprintf(stderr, "typev: CORRUPTION - invalid opcode at pc=%ld\n",
                tv_pc_offset(core, pc) - 1);
        return -1;
    }

#if !TV_USE_COMPUTED_GOTO
    default: {
        fprintf(stderr, "typev: unimplemented opcode %u at pc=%ld\n",
                bc_op(inst), tv_pc_offset(core, pc) - 1);
        return -1;
    }
    }
    goto dispatch_loop;
#endif

    return -1;
}

#if defined(TV_TESTING) || defined(TV_DEBUG_COUNTERS)
void tv_core_debug_dump_counters(void) {
    fprintf(stderr,
            "TVDBG_CORE select_resume=%llu select_wait_blocked=%llu "
            "select_wait_nonblocked=%llu\n",
            (unsigned long long)atomic_load_explicit(&dbg_select_resume_count,
                                                     memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_select_wait_blocked,
                                                     memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_select_wait_nonblocked,
                                                     memory_order_relaxed));
    fflush(stderr);
}
#endif
