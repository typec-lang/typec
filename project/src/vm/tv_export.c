#include "env/process_env.h"
#include "tv_export.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SANITIZE_ADDRESS__) || TV_HAS_FEATURE(address_sanitizer)
int tv_export_log_on(void) {
    static _Atomic int cached = -1;
    int on = atomic_load_explicit(&cached, memory_order_relaxed);
    if (on < 0) {
        on = tv_env_has("TV_EXPORT_LOG");
        atomic_store_explicit(&cached, on, memory_order_relaxed);
    }
    return on;
}
#endif

static void export_oom(void) {
    fputs("out of export space\n", stderr);
    exit(TV_EXIT_OOM);
}

tv_export_control* tv_export_control_create(tv_export_table* table) {
    tv_export_control* c = TV_MALLOC(sizeof *c);
    tv_fastlock_init(&c->lock);
    atomic_init(&c->refcount, 1);
    atomic_init(&c->current_table, table);
    atomic_init(&c->dir, NULL);
    c->stale_dirs = NULL;
    return c;
}

static tv_export_collection* collection_create(void) {
    tv_export_collection* c = TV_CALLOC(1, sizeof *c);
    for (uint32_t i = 0; i < TV_EXPORT_GROUPS; i++) {
        atomic_init(&c->states[i], 0);
        atomic_init(&c->published[i], 0);
    }
    for (uint32_t i = 0; i < TV_EXPORT_GROUPS / 64; i++)
        atomic_init(&c->available[i], UINT64_MAX);
    return c;
}

static void grow_page(tv_export_table* t) {
    if (!t->control) t->control = tv_export_control_create(t);
    tv_export_control* control = t->control;
    tv_export_dir* d = tv_export_dir_get(t);
    uint32_t n = tv_export_dir_count(d);
    if (n > UINT16_MAX) export_oom();
    tv_export_collection* c = collection_create();
    if (!d || n == d->cap) {
        uint32_t cap = d ? d->cap * 2 : 4;
        tv_export_dir* nd = TV_MALLOC(sizeof *nd + cap * sizeof nd->c[0]);
        nd->next_stale = NULL;
        nd->cap = cap;
        atomic_init(&nd->n, n);
        for (uint32_t i = 0; i < cap; i++)
            atomic_init(&nd->c[i], i < n ? tv_export_dir_col(d, i) : NULL);
        if (d) {
            d->next_stale = control->stale_dirs;
            control->stale_dirs = d;
        }
        atomic_store_explicit(&control->dir, nd, memory_order_release);
        d = nd;
    }
    atomic_store_explicit(&d->c[n], c, memory_order_release);
    atomic_store_explicit(&d->n, n + 1, memory_order_release);
}

/* The search starts at the active page and wraps, so groups come back in the order they were
 * claimed: with first-in first-out releases the next free group is found near the start. */
static void claim_group(tv_export_table* t) {
    uint32_t start = t->active_col;
    for (;;) {
        tv_export_dir* d = tv_export_dir_get(t);
        uint32_t n = tv_export_dir_count(d);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t ci = (start + k) % n;
            tv_export_collection* c = tv_export_dir_col(d, ci);
            for (uint32_t wi = 0; wi < TV_EXPORT_GROUPS / 64; wi++) {
                uint64_t available = atomic_load_explicit(&c->available[wi], memory_order_acquire);
                while (available) {
                    uint32_t bit = (uint32_t)__builtin_ctzll(available);
                    uint64_t flag = UINT64_C(1) << bit;
                    atomic_fetch_and_explicit(&c->available[wi], ~flag, memory_order_acq_rel);
                    uint32_t group = wi * 64 + bit;
                    uint64_t state = atomic_load_explicit(&c->states[group], memory_order_acquire);
                    uint32_t generation = (uint32_t)(state >> 32);
                    if ((uint32_t)state) abort();
                    if (generation == UINT32_MAX) {
                        available &= ~flag;
                        continue;
                    }
                    uint32_t first = group == 0 ? 1 : 0;
                    memset(&c->ptrs[group * TV_EXPORT_GROUP_SIZE], 0,
                           TV_EXPORT_GROUP_SIZE * sizeof c->ptrs[0]);
                    atomic_store_explicit(&c->published[group], first, memory_order_release);
                    uint32_t mask = UINT32_MAX & ~tv_export_published_mask(first);
                    state = ((uint64_t)(generation + 1) << 32) | mask;
                    atomic_store_explicit(&c->states[group], state, memory_order_release);
                    t->active_col = ci;
                    t->active_group = (uint16_t)group;
                    t->next_slot = (uint16_t)first;
                    return;
                }
            }
        }
        grow_page(t);
        start = n;
    }
}

uint32_t tv_export_alloc(tv_export_table* t, void* ptr) {
    if (t->next_slot == TV_EXPORT_GROUP_SIZE) claim_group(t);
    tv_export_collection* c = tv_export_dir_col(tv_export_dir_get(t), t->active_col);
    uint32_t local = t->next_slot++;
    uint32_t slot = t->active_group * TV_EXPORT_GROUP_SIZE + local;
    c->ptrs[slot] = ptr;
    atomic_store_explicit(&c->published[t->active_group], local + 1, memory_order_release);
    return tv_export_handle_make((uint16_t)t->active_col, (uint16_t)slot);
}

static tv_export_collection* find_slot(tv_export_control* control, uint32_t handle) {
    if (!control || !handle || handle == UINT32_MAX) return NULL;
    tv_export_dir* d = atomic_load_explicit(&control->dir, memory_order_acquire);
    uint32_t col = tv_export_handle_col(handle);
    uint32_t slot = tv_export_handle_slot(handle);
    if (!d || col >= tv_export_dir_count(d) || slot >= TV_EXPORT_PAGE_SIZE) return NULL;
    tv_export_collection* c = tv_export_dir_col(d, col);
    uint32_t published = atomic_load_explicit(&c->published[slot / TV_EXPORT_GROUP_SIZE], memory_order_acquire);
    return slot % TV_EXPORT_GROUP_SIZE < published ? c : NULL;
}

uint32_t tv_export_handle_generation(tv_export_table* t, uint32_t handle) {
    tv_export_collection* c = find_slot(t->control, handle);
    if (!c) return 0;
    return (uint32_t)(atomic_load_explicit(
        &c->states[tv_export_handle_slot(handle) / TV_EXPORT_GROUP_SIZE], memory_order_acquire) >> 32);
}

static tv_export_control* capture(tv_export_table* t, uint32_t handle,
                                  uint32_t* generation, int owner) {
    if (generation) *generation = 0;
    if (!t || !t->control || !handle || handle == UINT32_MAX) return NULL;
    tv_export_control* control = t->control;
    if (!owner) tv_fastlock_lock(&control->lock);
    tv_export_collection* c = find_slot(control, handle);
    tv_export_control* result = NULL;
    if (c) {
        uint32_t slot = tv_export_handle_slot(handle);
        uint64_t state = atomic_load_explicit(&c->states[slot / TV_EXPORT_GROUP_SIZE], memory_order_acquire);
        if ((uint32_t)state & (UINT32_C(1) << (slot % TV_EXPORT_GROUP_SIZE))) {
            if (owner) {
                if (!t->lease_credits) {
                    atomic_fetch_add_explicit(&control->refcount, 64, memory_order_relaxed);
                    t->lease_credits = 64;
                }
                t->lease_credits--;
            } else {
                atomic_fetch_add_explicit(&control->refcount, 1, memory_order_relaxed);
            }
            if (generation) *generation = (uint32_t)(state >> 32);
            result = control;
        }
    }
    if (!owner) tv_fastlock_unlock(&control->lock);
    return result;
}

tv_export_control* tv_export_capture_lease(tv_export_table* t, uint32_t handle, uint32_t* generation) {
    return capture(t, handle, generation, 0);
}
tv_export_control* tv_export_capture_owner_lease(tv_export_table* t, uint32_t handle, uint32_t* generation) {
    return capture(t, handle, generation, 1);
}

static void release_group(tv_export_collection* c, uint32_t group, uint32_t generation, uint32_t mask) {
    uint64_t state = atomic_load_explicit(&c->states[group], memory_order_acquire);
    for (;;) {
        if (generation && (uint32_t)(state >> 32) != generation) return;
        uint32_t live = (uint32_t)state;
        if (!(live & mask)) return;
        uint64_t desired = state & ~(uint64_t)mask;
        if (atomic_compare_exchange_weak_explicit(&c->states[group], &state, desired,
                                                 memory_order_acq_rel, memory_order_acquire)) {
#ifdef TV_EXPORT_TEST_HOOKS
            extern void tv_export_test_after_decrement(void);
            tv_export_test_after_decrement();
#endif
            if (!(uint32_t)desired && (uint32_t)(desired >> 32) != UINT32_MAX)
                atomic_fetch_or_explicit(&c->available[group / 64],
                    UINT64_C(1) << (group % 64), memory_order_release);
            return;
        }
    }
}

void tv_export_release_batch_control(tv_export_control* control,
                                     const tv_export_release_item* items, uint32_t count) {
    if (!control || !count) return;
    if (!atomic_load_explicit(&control->current_table, memory_order_acquire)) return;
    uint32_t i = 0;
    while (i < count) {
        uint32_t handle = items[i].handle;
        uint32_t generation = items[i].generation;
        tv_export_collection* c = find_slot(control, handle);
        if (!c) { i++; continue; }
        uint32_t group = tv_export_handle_slot(handle) / TV_EXPORT_GROUP_SIZE;
        uint32_t mask = UINT32_C(1) << (tv_export_handle_slot(handle) % TV_EXPORT_GROUP_SIZE);
        i++;
        while (i < count && items[i].generation == generation &&
               tv_export_handle_col(items[i].handle) == tv_export_handle_col(handle) &&
               tv_export_handle_slot(items[i].handle) / TV_EXPORT_GROUP_SIZE == group &&
               find_slot(control, items[i].handle) == c) {
            mask |= UINT32_C(1) << (tv_export_handle_slot(items[i].handle) % TV_EXPORT_GROUP_SIZE);
            i++;
        }
        release_group(c, group, generation, mask);
    }
}

void tv_export_release_control(tv_export_control* c, uint32_t handle, uint32_t generation) {
    tv_export_release_item item = {handle, generation};
    tv_export_release_batch_control(c, &item, 1);
}
void tv_export_release(tv_export_table* t, uint32_t handle, uint32_t generation) {
    tv_export_release_control(t->control, handle, generation);
}
void tv_export_clear(tv_export_table* t, uint32_t handle) { tv_export_release(t, handle, 0); }

tv_export_control* tv_export_control_acquire(tv_export_table* t) {
    if (!t || !t->control) return NULL;
    atomic_fetch_add_explicit(&t->control->refcount, 1, memory_order_relaxed);
    return t->control;
}
void tv_export_control_release(tv_export_control* c) { tv_export_control_release_many(c, 1); }
void tv_export_control_release_many(tv_export_control* c, uint32_t count) {
    if (!c || !count) return;
    if (atomic_fetch_sub_explicit(&c->refcount, count, memory_order_acq_rel) == count) {
        tv_export_dir* d = atomic_load_explicit(&c->dir, memory_order_relaxed);
        for (uint32_t i = 0; i < tv_export_dir_count(d); i++) TV_FREE(tv_export_dir_col(d, i));
        TV_FREE(d);
        d = c->stale_dirs;
        while (d) { tv_export_dir* next = d->next_stale; TV_FREE(d); d = next; }
        tv_fastlock_destroy(&c->lock);
        TV_FREE(c);
    }
}

uint32_t tv_export_live_count(tv_export_table* t) {
    tv_export_dir* d = tv_export_dir_get(t);
    uint32_t count = 0;
    for (uint32_t ci = 0; ci < tv_export_dir_count(d); ci++) {
        tv_export_collection* c = tv_export_dir_col(d, ci);
        for (uint32_t group = 0; group < TV_EXPORT_GROUPS; group++) {
            uint32_t used = atomic_load_explicit(&c->published[group], memory_order_acquire);
            uint32_t mask = (uint32_t)atomic_load_explicit(&c->states[group], memory_order_acquire);
            count += (uint32_t)__builtin_popcount(mask & tv_export_published_mask(used));
        }
    }
    return count;
}
int tv_export_table_is_empty(tv_export_table* t) { return tv_export_live_count(t) == 0; }

void tv_export_mark_roots(tv_export_table* t, void (*mark_fn)(void*, void*), void* gc) {
    if (!t->control) return;
    tv_fastlock_lock(&t->control->lock);
    tv_export_dir* d = tv_export_dir_get(t);
    for (uint32_t ci = 0; ci < tv_export_dir_count(d); ci++) {
        tv_export_collection* c = tv_export_dir_col(d, ci);
        for (uint32_t group = 0; group < TV_EXPORT_GROUPS; group++) {
            uint32_t used = atomic_load_explicit(&c->published[group], memory_order_acquire);
            uint32_t mask = (uint32_t)atomic_load_explicit(&c->states[group], memory_order_acquire);
            mask &= tv_export_published_mask(used);
            while (mask) {
                uint32_t bit = (uint32_t)__builtin_ctz(mask);
                void* ptr = c->ptrs[group * TV_EXPORT_GROUP_SIZE + bit];
                if (ptr) mark_fn(gc, ptr);
                mask &= mask - 1;
            }
        }
    }
    tv_fastlock_unlock(&t->control->lock);
}

void tv_export_table_destroy(tv_export_table* t) {
    tv_export_control* c = t->control;
    if (!c) return;
    tv_fastlock_lock(&c->lock);
    atomic_store_explicit(&c->current_table, NULL, memory_order_release);
    uint32_t references = t->lease_credits + 1;
    t->control = NULL;
    t->lease_credits = 0;
    tv_fastlock_unlock(&c->lock);
    tv_export_control_release_many(c, references);
}
void tv_export_table_move_from(tv_export_table* dst, tv_export_table* src) {
    tv_export_control* c = src->control;
    if (!c) {
        tv_export_table_init_lazy(dst);
        return;
    }
    tv_fastlock_lock(&c->lock);
    *dst = *src;
    atomic_store_explicit(&c->current_table, dst, memory_order_release);
    tv_fastlock_unlock(&c->lock);
    tv_export_table_init(src);
}
