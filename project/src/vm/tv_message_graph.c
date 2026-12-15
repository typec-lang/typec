/* Experimental bounded compaction BEFORE publication. Receiver roots never
 * contain source addresses. No GC, finalizers, or user code may run here. */
#include "typev.h"
#include "tvgc_core.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
extern void* tv_asm_struct_alloc(tv_gc*, tv_loaded_program*, uint32_t);
extern int tv_message_compact_mixed(tv_core*, tv_gc*, tv_reg*);
#define GRAPH_MAX_OBJECTS 16
#define GRAPH_MAX_BYTES 1024
#ifdef TVGC_STAT
static uint64_t graph_copies, graph_objects, graph_bytes, graph_peak_arenas;
static void graph_dump(void) {
    fprintf(stderr, "GRAPH_STAT copies=%llu objects=%llu bytes=%llu peak_receiver_arenas=%llu\n",
        (unsigned long long)graph_copies, (unsigned long long)graph_objects,
        (unsigned long long)graph_bytes, (unsigned long long)graph_peak_arenas);
}
#endif
int tv_message_compact_graph(tv_core* core, tv_gc* source, tv_reg* root) {
    static _Thread_local int enabled = -1;
    if (enabled < 0) {
        const char* e = getenv("TV_MESSAGE_GRAPH_COPY"); enabled = e && e[0] == '2' ? 2 : e && e[0] == '1';
#ifdef TVGC_STAT
        if (enabled) atexit(graph_dump); /* diagnostic builds: one worker only */
#endif
    }
    if (enabled == 2) return tv_message_compact_mixed(core, source, root);
    if (!enabled || !root->ptr || !core->program || source->fin_count ||
        source->imm_count || source->strtab_count || source->huge.count ||
        source->ext_cells || source->arena_count > 2 ||
        source->cells_allocated > GRAPH_MAX_BYTES / TVGC_CELL_BYTES) return 0;
    tv_struct* from[GRAPH_MAX_OBJECTS];
    tv_struct* to[GRAPH_MAX_OBJECTS];
    unsigned count = 1; size_t bytes = 0;
    from[0] = (void*)root->ptr;
    /* Validate the ENTIRE graph before allocating or changing either heap.
     * A tiny graph containing an unsupported object falls back to arena move. */
    for (unsigned at = 0; at < count; at++) {
        tv_struct* s = from[at];
        tvgc_arena* a = tvgc_resolve(source, s);
        if (!a || !tvgc_bm_test(tvgc_arena_block_bm(a), tvgc_cell_of(s))) return 0;
        if (s->header.type != TV_OBJ_STRUCT && s->header.type != TV_OBJ_STRUCT_PTR) return 0;
        if (s->shape_id >= core->program->num_structs) return 0;
        tv_loaded_struct_shape* shape = &core->program->struct_shapes[s->shape_id];
        bytes += shape->tmpl.total_size;
        if (bytes > GRAPH_MAX_BYTES) return 0;
        for (unsigned i = 0; i < s->nfields; i++) {
            if (!((s->ptrbm[i >> 3] >> (i & 7)) & 1) || !s->data[i]) continue;
            tv_struct* child = (void*)(uintptr_t)s->data[i];
            unsigned j = 0; while (j < count && from[j] != child) j++;
            if (j == count) {
                if (count == GRAPH_MAX_OBJECTS) return 0;
                from[count++] = child;
            }
        }
    }

    tv_gc* gc = core->gc;
    int64_t trip = gc->alloc_trip; uint8_t stress = gc->in_stress;
    uint64_t before = gc->cells_allocated;
    gc->alloc_trip = INT64_MAX / 2; gc->in_stress = 1;
    for (unsigned at = 0; at < count; at++) {
        tv_struct* s = from[at];
        tv_loaded_struct_shape* shape = &core->program->struct_shapes[s->shape_id];
        to[at] = tv_asm_struct_alloc(gc, core->program, s->shape_id);
        if (!to[at]) { fprintf(stderr, "FATAL: graph message allocation failed\n"); abort(); }
        memcpy(to[at]->data, s->data, shape->data_size);
        if (shape->nullbm_bytes) memcpy(tv_struct_nullbm(to[at]), tv_struct_nullbm(s), shape->nullbm_bytes);
    }
    for (unsigned at = 0; at < count; at++) {
        tv_struct* s = to[at];
        for (unsigned i = 0; i < s->nfields; i++) {
            if (!((s->ptrbm[i >> 3] >> (i & 7)) & 1) || !s->data[i]) continue;
            unsigned j = 0; while (j < count && (uintptr_t)from[j] != s->data[i]) j++;
            if (j == count) abort(); /* checked before any allocation */
            s->data[i] = (uintptr_t)to[j];
        }
    }
    gc->in_stress = stress;
    gc->alloc_trip = trip - (int64_t)(gc->cells_allocated - before);
    root->ptr = (uintptr_t)to[0];
#ifdef TVGC_STAT
    graph_copies++; graph_objects += count; graph_bytes += bytes;
    if (gc->arena_count > graph_peak_arenas) graph_peak_arenas = gc->arena_count;
#endif
    if (gc->state != TVGC_PHASE_PAUSE || gc->alloc_trip <= 0) core->safepoint_counter = 1;
    return 1;
}
