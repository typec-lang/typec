#ifndef TVGC_GRAY_H
#define TVGC_GRAY_H

#include "tvgc_arena.h"

typedef struct tvgc_gray_queue {
    tvgc_arena** heap;
    uint32_t size;
    uint32_t cap;
} tvgc_gray_queue;


uint32_t tvgc_gray_push(tvgc_arena* a, uint16_t cell);

static inline uint16_t tvgc_gray_pop(tvgc_arena* a) {
    return a->gray_stack[--a->gray_count];
}

void tvgc_gray_free(tvgc_arena* a);


void        tvgc_gq_init(tvgc_gray_queue* q);
void        tvgc_gq_destroy(tvgc_gray_queue* q);

static inline int tvgc_gq_empty(const tvgc_gray_queue* q) { return q->size == 0; }

uint32_t    tvgc_gq_push(tvgc_gray_queue* q, tvgc_arena* a);

tvgc_arena* tvgc_gq_pop(tvgc_gray_queue* q);

void        tvgc_gq_remove(tvgc_gray_queue* q, tvgc_arena* a);

void        tvgc_gq_clear(tvgc_gray_queue* q);

int         tvgc_gq_check(const tvgc_gray_queue* q, char* why, size_t whysz);

#endif
