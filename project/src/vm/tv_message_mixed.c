/* Bounded copy before publication. All edges are validated before allocating;
 * no collection or user code can run until every copied edge is repaired. */
#include "typev.h"
#include "tvgc_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void* tv_asm_struct_alloc(tv_gc*, tv_loaded_program*, uint32_t);
extern void* tv_asm_arr_alloc(tv_gc*, uint64_t, uint8_t);
#define MIXED_OBJECTS 16
#define MIXED_BYTES 1024
#ifdef TVGC_STAT
static _Atomic uint64_t mixed_attempts, mixed_copies, mixed_objects, mixed_bytes;
static atomic_flag mixed_registered = ATOMIC_FLAG_INIT;
static void mixed_dump(void) {
    fprintf(stderr, "MIXED_STAT attempts=%llu copies=%llu objects=%llu bytes=%llu\n",
        (unsigned long long)atomic_load(&mixed_attempts),
        (unsigned long long)atomic_load(&mixed_copies),
        (unsigned long long)atomic_load(&mixed_objects),
        (unsigned long long)atomic_load(&mixed_bytes));
}
#endif

typedef struct mixed_graph {
    void* from[MIXED_OBJECTS];
    void* to[MIXED_OBJECTS];
    unsigned count;
    size_t bytes;
} mixed_graph;

static int mixed_add(mixed_graph* g, uintptr_t p) {
    if (!p) return 1;
    for (unsigned i = 0; i < g->count; i++)
        if ((uintptr_t)g->from[i] == p) return 1;
    if (g->count == MIXED_OBJECTS) return 0;
    g->from[g->count++] = (void*)p;
    return 1;
}
static uintptr_t mixed_forward(const mixed_graph* g, uintptr_t p) {
    if (!p) return 0;
    for (unsigned i = 0; i < g->count; i++)
        if ((uintptr_t)g->from[i] == p) return (uintptr_t)g->to[i];
    abort(); /* validated before allocation */
}
static int mixed_literal(tv_loaded_program* prog, void* p) {
    /* Only exact program literals may originate outside the message heap.
     * They are copied too, so the delivered graph remains receiver-owned. */
    for (uint32_t i = 0; i < prog->num_strings; i++)
        if (prog->literals[i] == p) return 1;
    return 0;
}
static int mixed_array_ok(const tv_array* a) {
    return !(a->ext_flags & ~TV_ARRAY_EXT_NULLABLE) && a->len <= a->cap &&
        a->esize && a->esize <= 63 &&
        a->len <= MIXED_BYTES / a->esize && (!a->len || a->data) &&
        (!a->isptr || a->esize == sizeof(uintptr_t)) &&
        (!!a->isptr == (a->header.type == TV_OBJ_ARRAY_PTR)) &&
        (!(a->ext_flags & TV_ARRAY_EXT_NULLABLE) || !a->len || a->nullbm);
}

int tv_message_compact_mixed(tv_core* core, tv_gc* source, tv_reg* root) {
#ifdef TVGC_STAT
    if (!atomic_flag_test_and_set(&mixed_registered)) atexit(mixed_dump);
    atomic_fetch_add(&mixed_attempts, 1);
#endif
    if (!source || !root->ptr || !core->program || source->imm_count ||
        source->huge.count || source->arena_count > 2 ||
        source->fin_count > MIXED_OBJECTS || source->strtab_count > MIXED_OBJECTS ||
        source->ext_cells < 0 || source->ext_cells > MIXED_BYTES / TVGC_CELL_BYTES ||
        source->cells_allocated + (uint64_t)source->ext_cells > MIXED_BYTES / TVGC_CELL_BYTES)
        return 0;
    /* Source destruction may free ordinary array buffers, but must not invoke
     * resource callbacks. Include unreachable finalizable objects in this gate. */
    for (unsigned i = 0; i < source->fin_count; i++) {
        tv_obj_header* h = source->finals[i];
        if ((h->type != TV_OBJ_ARRAY && h->type != TV_OBJ_ARRAY_PTR) ||
            !mixed_array_ok((tv_array*)h)) return 0;
    }
    mixed_graph g = {0};
    mixed_add(&g, root->ptr);
    for (unsigned at = 0; at < g.count; at++) {
        tv_obj_header* h = g.from[at];
        tvgc_arena* arena = tvgc_resolve(source, h);
        if (!arena || !tvgc_bm_test(tvgc_arena_block_bm(arena), tvgc_cell_of(h))) {
            if (!mixed_literal(core->program, h)) return 0;
        }
        switch (h->type) {
        case TV_OBJ_STRUCT:
        case TV_OBJ_STRUCT_PTR: {
            tv_struct* s = (tv_struct*)h;
            if (s->shape_id >= core->program->num_structs) return 0;
            g.bytes += core->program->struct_shapes[s->shape_id].tmpl.total_size;
            for (unsigned i = 0; i < s->nfields; i++)
                if (((s->ptrbm[i >> 3] >> (i & 7)) & 1) &&
                    !mixed_add(&g, s->data[i])) return 0;
            break;
        }
        case TV_OBJ_ARRAY:
        case TV_OBJ_ARRAY_PTR: {
            tv_array* a = (tv_array*)h;
            if (!mixed_array_ok(a)) return 0;
            g.bytes += sizeof(*a) + a->len * a->esize +
                ((a->ext_flags & TV_ARRAY_EXT_NULLABLE) ? TV_ARR_NB_BYTES(a->len) : 0);
            if (a->isptr)
                for (uint64_t i = 0; i < a->len; i++)
                    if (!mixed_add(&g, ((uintptr_t*)a->data)[i])) return 0;
            break;
        }
        case TV_OBJ_STRING: {
            tv_string* s = (tv_string*)h;
            if (s->len > MIXED_BYTES || !s->data) return 0;
            g.bytes += sizeof(*s) + s->len + 1;
            break;
        }
        default: return 0;
        }
        if (g.bytes > MIXED_BYTES) return 0;
    }
    tv_gc* gc = core->gc;
    int64_t trip = gc->alloc_trip;
    uint8_t stress = gc->in_stress;
    uint64_t before = gc->cells_allocated;
    gc->alloc_trip = INT64_MAX / 2;
    gc->in_stress = 1;
    for (unsigned at = 0; at < g.count; at++) {
        tv_obj_header* h = g.from[at];
        switch (h->type) {
        case TV_OBJ_STRUCT:
        case TV_OBJ_STRUCT_PTR: {
            tv_struct* s = (tv_struct*)h;
            tv_loaded_struct_shape* shape = &core->program->struct_shapes[s->shape_id];
            tv_struct* d = g.to[at] = tv_asm_struct_alloc(gc, core->program, s->shape_id);
            if (!d) abort();
            memcpy(d->data, s->data, shape->data_size);
            if (shape->nullbm_bytes)
                memcpy(tv_struct_nullbm(d), tv_struct_nullbm(s), shape->nullbm_bytes);
            break;
        }
        case TV_OBJ_ARRAY:
        case TV_OBJ_ARRAY_PTR: {
            tv_array* s = (tv_array*)h;
            uint8_t shape = s->isptr | (s->esize << 1) |
                ((s->ext_flags & TV_ARRAY_EXT_NULLABLE) ? 128 : 0);
            tv_array* d = g.to[at] = tv_asm_arr_alloc(gc, s->len, shape);
            if (!d) abort();
            if (s->len) {
                memcpy(d->data, s->data, s->len * s->esize);
                if (s->ext_flags & TV_ARRAY_EXT_NULLABLE)
                    memcpy(d->nullbm, s->nullbm, TV_ARR_NB_BYTES(s->len));
            }
            break;
        }
        case TV_OBJ_STRING: {
            tv_string* s = (tv_string*)h;
            tv_string* d = g.to[at] = tv_gc_alloc(gc, sizeof(*d) + s->len + 1, TV_OBJ_STRING);
            if (!d) abort();
            d->len = s->len; d->char_count = s->char_count;
            d->hash = 0; /* receiver may use a different intern hash policy */
            d->data = (uint8_t*)(d + 1);
            memcpy(d->data, s->data, s->len);
            d->data[s->len] = 0;
            break;
        }
        default: abort();
        }
    }
    for (unsigned at = 0; at < g.count; at++) {
        tv_obj_header* h = g.to[at];
        if (h->type == TV_OBJ_STRUCT_PTR) {
            tv_struct* s = (tv_struct*)h;
            for (unsigned i = 0; i < s->nfields; i++)
                if ((s->ptrbm[i >> 3] >> (i & 7)) & 1)
                    s->data[i] = mixed_forward(&g, s->data[i]);
        } else if (h->type == TV_OBJ_ARRAY_PTR) {
            tv_array* a = (tv_array*)h;
            for (uint64_t i = 0; i < a->len; i++)
                ((uintptr_t*)a->data)[i] = mixed_forward(&g, ((uintptr_t*)a->data)[i]);
        }
    }
    gc->in_stress = stress;
    gc->alloc_trip = trip - (int64_t)(gc->cells_allocated - before);
    root->ptr = (uintptr_t)g.to[0];
#ifdef TVGC_STAT
    atomic_fetch_add(&mixed_copies, 1);
    atomic_fetch_add(&mixed_objects, g.count);
    atomic_fetch_add(&mixed_bytes, g.bytes);
#endif
    if (gc->state != TVGC_PHASE_PAUSE || gc->alloc_trip <= 0) core->safepoint_counter = 1;
    return 1;
}
