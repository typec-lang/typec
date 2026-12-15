#include "../typev.h"
#include "../tvgc_core.h"
#include "../vm_asm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(test, label) do { \
    if (!(test)) { fprintf(stderr, "FAIL: %s (offset %u)\n", label, offset); failures++; } \
} while (0)

static void check_scan(unsigned offset, int path) {
    tv_gc* gc = tv_gc_init();
    if (!gc) { failures++; return; }
    tv_reg regs[264] = {{0}};
    tv_regfile rf = {0};
    rf.regs = regs;
    rf.capacity = 264;
    uint32_t code[1] = {0};
    uint8_t map[5] = {0, 0, 0, 0, 2};
    tv_loaded_function functions[2] = {{0}};
    functions[0].base = code;
    functions[0].code_size = 1;
    functions[0].max_reg = 1;
    if (path == 1) {
        functions[0].gc_map_count = 1;
        functions[0].gc_map_bpe = 1;
        functions[0].gc_map_data = map;
    }
    functions[1].base = code;
    functions[1].code_size = 1;
    tv_loaded_program program = {0};
    program.functions = functions;
    program.num_functions = 2;
    tv_core core = {0};
    core.gc = gc;
    core.program = &program;
    core.active_regfile = &rf;
    core.base_regfile = &rf;
    core.base = regs;
    core.gc_saved_pc = code;
    gc->core = &core;
    gc->ctx = &core;

    tv_struct* suspect = tv_gc_calloc_nogc(gc, sizeof *suspect, TV_OBJ_STRUCT_PTR);
    tv_struct* aligned = tv_gc_calloc_nogc(gc, sizeof *aligned, TV_OBJ_STRUCT_PTR);
    CHECK(suspect && aligned, "allocate fixture");
    if (!suspect || !aligned) { tv_gc_destroy(gc); return; }
    tvgc_clear_gray(suspect);
    tvgc_clear_gray(aligned);
    unsigned char before[sizeof *suspect];
    memcpy(before, suspect, sizeof before);
    uint32_t slot = path == 2 ? FRAME_STRIDE(1) : 0;
    regs[slot].ptr = (uintptr_t)suspect + offset;
    regs[slot + 1].ptr = (uintptr_t)aligned;

    tv_coroutine* co = NULL;
    tv_reg co_regs[8] = {{0}};
    if (path == 3) {
        co = tv_gc_calloc_nogc(gc, sizeof *co, TV_OBJ_COROUTINE);
        CHECK(co != NULL, "allocate continuation");
        if (!co) { tv_gc_destroy(gc); return; }
        co->regfile.regs = co_regs;
        co->regfile.capacity = 8;
        co->saved_caller_regfile = &rf;
        co->saved_caller_func_idx = 0;
        co->saved_caller_pc = code + 1;
        core.active_regfile = &co->regfile;
        core.base = co_regs;
        core.current_func_idx = 1;
    }

    gc->scan_roots(gc, &core);
    CHECK(!tvgc_is_marked(gc, suspect), "unaligned word must not mark its containing object");
    CHECK(memcmp(before, suspect, sizeof before) == 0, "unaligned word must not change object bytes");
    CHECK(tvgc_is_marked(gc, aligned), "aligned root must still mark");

    /* Root both objects explicitly before collecting; the scan must leave their
     * contents usable across a real collection, including under GC stress. */
    core.active_regfile = &rf;
    core.base = regs;
    core.current_func_idx = 0;
    functions[0].gc_map_count = 0;
    regs[0].ptr = (uintptr_t)suspect;
    regs[1].ptr = (uintptr_t)aligned;
    if (co) { co->regfile.regs = NULL; co->regfile.capacity = 0; }
    tvgc_collect_now(gc);
    CHECK(suspect->header.type == TV_OBJ_STRUCT_PTR, "rooted object survives collection");
    CHECK(aligned->header.type == TV_OBJ_STRUCT_PTR, "aligned object survives collection");
    tv_gc_destroy(gc);
}

int main(void) {
    for (int path = 0; path < 4; path++)
        for (unsigned offset = 1; offset < TVGC_CELL_BYTES; offset++)
            check_scan(offset, path);
    if (failures) fprintf(stderr, "%d root scan failures\n", failures);
    else puts("unaligned conservative roots rejected; aligned roots preserved");
    return failures ? 1 : 0;
}
