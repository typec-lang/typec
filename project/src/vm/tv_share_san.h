#ifndef TV_SHARE_SAN_H
#define TV_SHARE_SAN_H

#include <stdint.h>
#include "typev.h"

struct tv_core;
struct tv_process;
struct tv_proc_wrapper;

#define TV_EXIT_SHARE_RACE 72
#define TV_EXIT_SHARE_GUARD 73

/* The form of the same rule that is part of every run, for changes of shape only: the marks are
 * the sanitizer's, and an object with a mark carries `_shared` in its header, which the room test
 * of a push and the barrier of a reference store already reach. */
extern int tv_guard_on;

/* Rare paths called from the interpreter's one large function: cold, and with a calling convention
 * that saves the registers in the callee, so the callers keep nothing alive for them. */
#if defined(__clang__) && (defined(__aarch64__) || defined(__x86_64__))
#define TV_GUARD_CALL __attribute__((cold, noinline, preserve_most))
#define TV_GUARD_WARM __attribute__((noinline, preserve_most))     /* not cold: a push or a pop the guard makes in place */
#elif defined(__GNUC__)
#define TV_GUARD_CALL __attribute__((cold, noinline))
#define TV_GUARD_WARM __attribute__((noinline))
#else
#define TV_GUARD_CALL
#define TV_GUARD_WARM
#endif
TV_GUARD_CALL void tv_guard_shape(struct tv_core* core, void* obj, const char* what, const uint32_t* pc);
#ifdef TV_GUARD_PROBE
TV_GUARD_CALL void tv_guard_ref(struct tv_core* core, void* obj, const void* slot, uint64_t value, const uint32_t* pc);
#define TV_GUARD_REF(obj, slot, val) tv_guard_ref(core, (void*)(obj), (const void*)(slot), (uint64_t)(val), pc)
#else
#define TV_GUARD_REF(obj, slot, val) tv_guard_shape(core, (void*)(obj), "an object (a reference stored into it)", pc)
#endif
/* A push that found no room in a frozen array: 1 when the guard made it, the array still frozen. */
TV_GUARD_WARM int tv_guard_push(struct tv_core* core, tv_array* arr, uint64_t value, const uint32_t* pc);
/* A pop from a frozen array of numbers: 1 when the guard made it (the value in `*out`), the array still frozen. */
TV_GUARD_WARM int tv_guard_pop(struct tv_core* core, tv_array* arr, uint64_t* out);
/* The same push, from the assemblers' code for a push into a full frozen array (DISP_GUARD_PUSH). */
int tv_guard_push_asm(struct tv_core* core, tv_array* arr, uint64_t value);
/* What a spawn gives is only noted; the marks are placed when the child is started on its own. A
 * child that its parent runs and awaits in one step (PROC_RUN_AWAIT) gets none: the parent does
 * nothing while it runs. */
TV_GUARD_CALL void tv_guard_pend(struct tv_process* child, void* root);
TV_GUARD_CALL void tv_guard_start(struct tv_core* core, struct tv_process* child, const uint32_t* pc);
void tv_guard_detach(_Atomic uint64_t* marks, uint32_t capacity);
static inline void tv_guard_ended_set(uint64_t generation, _Atomic uint64_t* slot) {
    atomic_store(slot, generation);
}
static inline int tv_guard_ended_get(uint64_t generation, _Atomic uint64_t* slot) {
    return atomic_load(slot) >= generation;
}
void tv_guard_kids_grow(struct tv_process* parent);
void tv_guard_recent_flush(struct tv_process* proc);
void tv_guard_bare_wait(void);
int tv_guard_run_c(struct tv_core* core);
void tv_guard_note_arg(struct tv_core* core, struct tv_process* child, void* root);
int tv_guard_run_child(struct tv_core* core);

#ifdef TV_GUARD_STATS
extern int tv_guard_stats_on;
TV_GUARD_CALL void tv_guard_count_fused(uint32_t nroots);
#endif

/* A push found no room. With the guard, an array another process reads looks full: the writer is
 * stopped here, or the array, read by nobody any more, gets its capacity back. */
static inline int tv_guard_grow(struct tv_core* core, tv_array* arr, const uint32_t* pc, uint64_t* cap) {
    if (!TV_UNLIKELY(arr->header._shared)) return 1;
    tv_guard_shape(core, arr, "an array (push)", pc);
    *cap = arr->cap;
    return arr->len >= *cap;
}

#define TV_GUARD_SHAPE(obj, what) do { \
    if (TV_UNLIKELY(((tv_obj_header*)(obj))->_shared)) tv_guard_shape(core, (void*)(obj), (what), pc); \
} while (0)

void tv_san_init(void);
void tv_san_end(struct tv_process* proc, int status);
void tv_san_share(struct tv_core* core, const struct tv_process* reader, void* root, const uint32_t* pc);
void tv_san_share_owner(struct tv_core* core, const struct tv_proc_wrapper* owner, void* thunk, const uint32_t* pc);
void tv_guard_result(struct tv_core* core, void* result, const uint32_t* pc, void* handle, int pure);
void tv_san_publish(struct tv_core* core, void* value, const uint32_t* pc);
void tv_guard_handle_gone(struct tv_proc_wrapper* w);

#ifdef TV_TESTING
extern int tv_san_on;
int tv_san_run(struct tv_core* core);
unsigned long tv_san_delay_us(void);
void tv_san_write(struct tv_core* core, void* obj, const char* what, const uint32_t* pc);
void tv_san_result(struct tv_core* core, void* result, const uint32_t* pc);

#define TV_SAN_ON tv_san_on
#define TV_SAN_CHECK(action) do { if (TV_UNLIKELY(tv_san_on)) { action; } } while (0)
#else
#define TV_SAN_ON 0
#define TV_SAN_CHECK(action) ((void)0)
#endif

#define TV_MARKS_ON (tv_guard_on | TV_SAN_ON)
#define TV_SAN_WRITE(obj, what) TV_SAN_CHECK(tv_san_write(core, (void*)(obj), (what), pc))

#endif
