#include "tvgc_gray.h"
#include "tv_malloc.h"

#include <stdlib.h>
#include <stdio.h>


#define TVGC_GRAY_INIT_CAP 256

uint32_t tvgc_gray_push(tvgc_arena* a, uint16_t cell) {
    if (a->gray_count >= a->gray_cap) {
        uint32_t cap = a->gray_cap ? a->gray_cap * 2 : TVGC_GRAY_INIT_CAP;
        if (cap > TVGC_ARENA_CELLS) cap = (uint32_t)TVGC_ARENA_CELLS;
        if (a->gray_count >= cap) return 0;
        uint16_t* s = (uint16_t*)TV_REALLOC(a->gray_stack, cap * sizeof(uint16_t));
        if (!s) return 0;
        a->gray_stack = s;
        a->gray_cap = cap;
    }
    a->gray_stack[a->gray_count++] = cell;
    return 1;
}

void tvgc_gray_free(tvgc_arena* a) {
    TV_FREE(a->gray_stack);
    a->gray_stack = NULL;
    a->gray_cap = 0;
    a->gray_count = 0;
}


void tvgc_gq_init(tvgc_gray_queue* q) {
    q->heap = NULL;
    q->size = 0;
    q->cap = 0;
}

void tvgc_gq_destroy(tvgc_gray_queue* q) {
    TV_FREE(q->heap);
    tvgc_gq_init(q);
}

static inline uint32_t prio(const tvgc_arena* a) { return a->gray_count; }

static inline void place(tvgc_gray_queue* q, uint32_t slot, tvgc_arena* a) {
    q->heap[slot] = a;
    a->gray_qpos = slot;
}

static void sift_up(tvgc_gray_queue* q, uint32_t i) {
    tvgc_arena* a = q->heap[i];
    while (i > 0) {
        uint32_t parent = (i - 1) / 2;
        if (prio(q->heap[parent]) >= prio(a)) break;
        place(q, i, q->heap[parent]);
        i = parent;
    }
    place(q, i, a);
}

static void sift_down(tvgc_gray_queue* q, uint32_t i) {
    tvgc_arena* a = q->heap[i];
    for (;;) {
        uint32_t l = 2 * i + 1, r = l + 1, best = i;
        uint32_t bestp = prio(a);
        if (l < q->size && prio(q->heap[l]) > bestp) { best = l; bestp = prio(q->heap[l]); }
        if (r < q->size && prio(q->heap[r]) > bestp) { best = r; }
        if (best == i) break;
        place(q, i, q->heap[best]);
        i = best;
    }
    place(q, i, a);
}

uint32_t tvgc_gq_push(tvgc_gray_queue* q, tvgc_arena* a) {
    if (a->flags & TVGC_AF_IN_GRAY_Q) {
        sift_up(q, a->gray_qpos);
        sift_down(q, a->gray_qpos);
        return 1;
    }
    if (q->size >= q->cap) {
        uint32_t cap = q->cap ? q->cap * 2 : 16;
        tvgc_arena** h = (tvgc_arena**)TV_REALLOC(q->heap, cap * sizeof(*h));
        if (!h) return 0;
        q->heap = h;
        q->cap = cap;
    }
    a->flags |= (uint16_t)TVGC_AF_IN_GRAY_Q;
    place(q, q->size, a);
    q->size++;
    sift_up(q, q->size - 1);
    return 1;
}

tvgc_arena* tvgc_gq_pop(tvgc_gray_queue* q) {
    if (q->size == 0) return NULL;
    tvgc_arena* top = q->heap[0];
    q->size--;
    if (q->size > 0) {
        place(q, 0, q->heap[q->size]);
        sift_down(q, 0);
    }
    top->flags &= (uint16_t)~TVGC_AF_IN_GRAY_Q;
    return top;
}

void tvgc_gq_remove(tvgc_gray_queue* q, tvgc_arena* a) {
    if (!(a->flags & TVGC_AF_IN_GRAY_Q)) return;

    uint32_t slot = a->gray_qpos;
    if (slot >= q->size || q->heap[slot] != a) {
        a->flags &= (uint16_t)~TVGC_AF_IN_GRAY_Q;
        return;
    }

    q->size--;
    a->flags &= (uint16_t)~TVGC_AF_IN_GRAY_Q;
    if (slot != q->size) {
        tvgc_arena* moved = q->heap[q->size];
        place(q, slot, moved);
        sift_up(q, slot);
        sift_down(q, moved->gray_qpos);
    }
}

void tvgc_gq_clear(tvgc_gray_queue* q) {
    for (uint32_t i = 0; i < q->size; i++)
        q->heap[i]->flags &= (uint16_t)~TVGC_AF_IN_GRAY_Q;
    q->size = 0;
}

int tvgc_gq_check(const tvgc_gray_queue* q, char* why, size_t whysz) {
    for (uint32_t i = 0; i < q->size; i++) {
        tvgc_arena* a = q->heap[i];
        if (!a) { snprintf(why, whysz, "slot %u is NULL", i); return 1; }
        if (a->gray_qpos != i) {
            snprintf(why, whysz, "slot %u holds an arena that thinks it is at %u",
                     i, a->gray_qpos);
            return 1;
        }
        if (!(a->flags & TVGC_AF_IN_GRAY_Q)) {
            snprintf(why, whysz, "slot %u holds an arena whose queued flag is clear", i);
            return 1;
        }
        if (i > 0) {
            uint32_t parent = (i - 1) / 2;
            if (prio(q->heap[parent]) < prio(a)) {
                snprintf(why, whysz,
                         "heap property broken: slot %u (%u) above slot %u (%u)",
                         parent, prio(q->heap[parent]), i, prio(a));
                return 1;
            }
        }
    }
    return 0;
}
