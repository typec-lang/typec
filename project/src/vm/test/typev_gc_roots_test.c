#include "../typev.h"
#include "../tvgc_core.h"
#include "../vm_asm.h"
#include "gc_stress.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(test, label) do { \
    if (!(test)) { fprintf(stderr, "FAIL: %s (offset %u)\n", label, offset); failures++; } \
} while (0)

enum scan_path { TOP, MAPPED, ARG_WINDOW, SAVED_TOP, CALLER, SAVED_CALLER };

static void check_scan(unsigned offset, enum scan_path path, int expect_mark) {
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
    functions[0].framesize = FRAME_STRIDE(1) + 2;
    if (path == MAPPED) {
        functions[0].gc_map_count = 1;
        functions[0].gc_map_bpe = 1;
        functions[0].gc_map_data = map;
    }
    functions[1].base = code;
    functions[1].code_size = 1;
    functions[1].framesize = FRAME_STRIDE(0);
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
    uint32_t slot = path == ARG_WINDOW ? FRAME_STRIDE(1) : 0;
    regs[slot].ptr = (uintptr_t)suspect + offset;
    regs[slot + 1].ptr = (uintptr_t)aligned;

    if (path == CALLER || path == SAVED_CALLER) {
        /* The caller at base zero has no map. Only mode 1 scans its registers. */
        core.current_func_idx = 1;
        core.base = regs + FRAME_STRIDE(1);
        core.base[-2].ptr = (uintptr_t)(code + 1);
        ((uint8_t*)&core.base[-1].u64)[FRAME_META_MR] = 1;
        core.base[0].ptr = (uintptr_t)aligned;
    }

    tv_coroutine* co = NULL;
    tv_reg co_regs[8] = {{0}};
    if (path == SAVED_TOP || path == SAVED_CALLER) {
        co = tv_gc_calloc_nogc(gc, sizeof *co, TV_OBJ_COROUTINE);
        CHECK(co != NULL, "allocate continuation");
        if (!co) { tv_gc_destroy(gc); return; }
        co->regfile.regs = co_regs;
        co->regfile.capacity = 8;
        co->saved_caller_regfile = &rf;
        co->saved_caller_func_idx = core.current_func_idx;
        co->saved_caller_base_index = (uint32_t)(core.base - regs);
        co->saved_caller_pc = code + 1;
        core.active_regfile = &co->regfile;
        core.base = co_regs;
        core.current_func_idx = 1;
    }

    gc->scan_roots(gc, &core);
    CHECK(!!tvgc_is_marked(gc, suspect) == expect_mark, "unexpected mark on candidate root");
    if (!expect_mark)
        CHECK(memcmp(before, suspect, sizeof before) == 0, "unmarked object bytes changed");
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
#ifdef TVGC_VERIFY
    if (gc->stress == 1) {
        CHECK(tv_gc_calloc(gc, sizeof(tv_struct), TV_OBJ_STRUCT), "trigger stress collection");
        CHECK(gc->cycle_seq == 1 && gc->state == TVGC_PHASE_PAUSE, "stress collection ran");
    } else
#endif
        tvgc_collect_now(gc);
    CHECK(suspect->header.type == TV_OBJ_STRUCT_PTR, "rooted object survives collection");
    CHECK(aligned->header.type == TV_OBJ_STRUCT_PTR, "aligned object survives collection");
    tv_gc_destroy(gc);
}

static void check_window(unsigned offset, unsigned params, unsigned declared, unsigned capacity, unsigned end) {
    tv_gc* gc = tv_gc_init();
    if (!gc) { failures++; return; }
    tv_reg regs[264] = {{0}};
    tv_regfile rf = { .regs = regs, .capacity = capacity };
    tv_loaded_function fn = { .max_reg = 1, .num_params = params,
                              .framesize = FRAME_STRIDE(1) + declared };
    tv_loaded_program prog = { .num_functions = 1, .functions = &fn };
    tv_core core = { .gc = gc, .program = &prog, .active_regfile = &rf, .base = regs + offset };
    if (offset) ((uint8_t*)&core.base[-1].u64)[FRAME_META_MR] = 0;
    tv_struct* live = tv_gc_calloc_nogc(gc, sizeof *live, TV_OBJ_STRUCT_PTR);
    tv_struct* stale = tv_gc_calloc_nogc(gc, sizeof *stale, TV_OBJ_STRUCT_PTR);
    CHECK(live && stale, "allocate staged argument and stale callee value");
    if (live && stale) {
        if (end > offset + FRAME_STRIDE(1)) regs[end - 1].ptr = (uintptr_t)live;
        else core.base[0].ptr = (uintptr_t)live;
        regs[end].ptr = (uintptr_t)stale;
        gc->scan_roots(gc, &core);
        CHECK(tvgc_is_marked(gc, live), "last live slot lost");
        CHECK(!tvgc_is_marked(gc, stale), "first dead slot retained");
    }
    tv_gc_destroy(gc);
}

static void check_legacy_tail(void) {
    unsigned offset = 0;
    uint32_t tail[] = {0, make_ad(TAILREC, 10, 1)};
    uint32_t other[] = {0, make_abc(MB_POST, 0, 0, 1), 1, make_ad(TAILREC, 10, 1),
                        make_abc(SHARED_SPAWN, 0, 0, 0), 0, make_ad(FS_RET, 0, 1)};
    tv_loaded_function fns[2] = {
        { .max_reg = 9, .num_params = 10, .framesize = 13, .const_pool_slots = 1,
          .memory = tail, .base = tail + 1, .code_size = 1 },
        { .max_reg = 9, .num_params = 10, .framesize = 13, .const_pool_slots = 1,
          .memory = other, .base = other + 1, .code_size = 6 },
    };
    tv_loaded_program prog = { .version = TVBC_VERSION, .num_functions = 2, .functions = fns };
    unsigned char* bytes = NULL;
    size_t size = 0;
    CHECK(tv_serialize_program(&prog, &bytes, &size) == 0, "serialize legacy frames");
    if (!bytes) return;
    tv_loaded_program* loaded = tv_load_buffer(bytes, size);
    free(bytes);
    CHECK(loaded != NULL, "load legacy frames");
    if (!loaded) return;
    CHECK(loaded->functions[0].framesize == 22, "reserve ten arguments before staging");
    CHECK(loaded->functions[1].framesize == 13, "ignore tail opcode in capture data");
    tv_program_free(loaded);
}

int main(void) {
    if (test_gc_stress() < 0) return 2;
    int mode = tv_env_int("TV_PARANOID_ROOTS", 0);
#ifndef TVGC_VERIFY
    if (mode) {
        fprintf(stderr, "Paranoid root scans require -DTV_TESTING=ON\n");
        return 2;
    }
#endif
    for (enum scan_path path = TOP; path <= SAVED_CALLER; path++)
        for (unsigned offset = 1; offset < TVGC_CELL_BYTES; offset++)
            check_scan(offset, path, 0);
    /* A later environment change must leave the first scan's choice intact. */
    if (tv_env_set("TV_PARANOID_ROOTS", mode ? "0" : "1") != 0) return 2;
    check_scan(0, MAPPED, mode == 1 || mode == 2);  /* reported in modes 2 and 4 */
    check_scan(0, CALLER, mode == 1);
    check_scan(0, SAVED_CALLER, mode == 1);
    check_window(0, 0, 0, 264, 4);
    check_window(FRAME_STRIDE(0), 0, 2, 264, 9);
    check_window(FRAME_STRIDE(0), 2, 1, 264, 8);
    check_window(0, 0, 8, 7, 7);
    check_legacy_tail();
    if (failures) fprintf(stderr, "%d root scan failures\n", failures);
    else printf("Root scan mode %d passed\n", mode);
    return failures ? 1 : 0;
}
