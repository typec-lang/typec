#ifndef TV_GUARD_NUM_H
#define TV_GUARD_NUM_H

/* A push or a pop on a frozen array of numbers that no process reads (tv_share_san.c, g_num_keep).
 * The guard makes it in the room the array kept when it was frozen, and the array stays frozen.
 * The part here runs inline in the handlers' slow branch (the array looks full, or is frozen): the
 * process found, earlier, every gift of the array's set open, and has closed none of its gifts since. */

#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include "typev.h"
#include "tv_process.h"
#include "tvgc_core.h"

/* The array is a frozen array of numbers of the process's own heap. Its length changes by one
 * inside the room it kept; the length and the capacity stay equal, so the next push looks full. */
static inline void tv_guard_num_change(tv_array* a, int push, uint64_t v, uint64_t* out) {
    uint64_t len = a->len;
    uint32_t room = 0;
    if (a->_pad_ext) memcpy(&room, &a->bufring_buf_id, 4);
    uint8_t* at;
    if (push) {
        at = a->data + len * a->esize;
        switch (a->esize) { case 1: *at = (uint8_t)v; break; case 2: memcpy(at, &v, 2); break; case 4: memcpy(at, &v, 4); break; default: memcpy(at, &v, 8); break; }
        room--; len++;
    } else {                                     /* the slot keeps its number */
        len--; at = a->data + len * a->esize; *out = 0;
        switch (a->esize) { case 1: *out = *at; break; case 2: memcpy(out, at, 2); break; case 4: memcpy(out, at, 4); break; default: memcpy(out, at, 8); break; }
        room++;
    }
    /* one store for the two halves of the room, one for the length and the capacity: the next push
     * or pop reads them back at once, and smaller stores would not be forwarded to that load */
    memcpy(&a->bufring_buf_id, &room, 4);
    a->_pad_ext = (uint8_t)(room != 0);
    uint64_t lc[2] = { len, len };
    memcpy(&a->len, lc, sizeof lc);
}

/* The array may change in place: a frozen array of numbers, with room left for a push, of this
 * process's heap. Stamp, set and gifts are not looked at here. */
static inline int tv_guard_num_fits(tv_core* core, const tv_array* a, int push) {
    if ((tvgc_hdr_load(a) & TVGC_TYPE_MASK) != TV_OBJ_ARRAY || a->nullbm || a->ext_flags || !a->data || a->esize == 0 || a->esize > 8
            || (a->esize & (a->esize - 1)))
        return 0;
    uint32_t room = 0;
    if (a->_pad_ext) memcpy(&room, &a->bufring_buf_id, 4);
    if (push ? room == 0 : (a->len == 0 || room == UINT32_MAX)) return 0;
    return tvgc_in_cage(a) && atomic_load_explicit(&((tvgc_arena*)tvgc_arena_of(a))->owner, memory_order_relaxed) == (void*)core->gc;
}

/* The stamp of an array as one word: generation << 32 | slot. 0: the array carries no stamp. */
static inline uint64_t tv_guard_num_key(const tv_array* a) {
    uint32_t slot = atomic_load_explicit((_Atomic uint32_t*)((uint32_t*)a + 1), memory_order_relaxed);
    uint16_t gen = atomic_load_explicit((_Atomic uint16_t*)&a->header._vm, memory_order_relaxed);
    return slot ? ((uint64_t)gen << 32) | slot : 0;
}

/* 1: made, the array still frozen. 0: ask the guard (tv_guard_push, tv_guard_pop). */
static inline int tv_guard_num_quick(tv_core* core, tv_array* a, int push, uint64_t v, uint64_t* out) {
    tv_process* me = (tv_process*)core->owner_process;
    if (!me) return 0;
    uint64_t key = tv_guard_num_key(a);
    if (!key || (key != me->guard_open_key[0] && key != me->guard_open_key[1])) return 0;
    if (!tv_guard_num_fits(core, a, push)) return 0;
    tv_guard_num_change(a, push, v, out);
    return 1;
}

#endif
