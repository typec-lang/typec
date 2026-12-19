#include "../env/env.h"
#include "../env/process_env.h"
#include "../tv_runtime.h"
#include "../tv_channel.h"
#include "../vm_asm.h"
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "GC test: %s failed at line %d\n", #expr, __LINE__); \
    return 1; \
} } while (0)

static int check_allocations(tv_gc* gc, int mode) {
#ifdef TVGC_VERIFY
    CHECK(gc->stress == mode && !gc->in_stress);
#endif
    int64_t trip = gc->alloc_trip;
    CHECK(tv_gc_calloc_nogc(gc, sizeof(tv_struct), TV_OBJ_STRUCT));
    CHECK(gc->alloc_trip == trip && gc->cycle_seq == 0);
    for (int i = 1; i <= 2; i++) {
        CHECK(tv_gc_calloc(gc, sizeof(tv_struct), TV_OBJ_STRUCT));
        if (mode == 2) {
            CHECK(gc->cycle_seq == 1);
            CHECK(gc->state == (i == 1 ? TVGC_PHASE_MARK : TVGC_PHASE_SWEEP));
        } else {
            CHECK(gc->cycle_seq == (uint64_t)(mode * i));
            CHECK(gc->state == TVGC_PHASE_PAUSE);
            if (!mode) CHECK(gc->alloc_trip == trip - i * (int64_t)tvgc_cells_for(sizeof(tv_struct)));
        }
    }
    return 0;
}

static unsigned visits;

static size_t count_visit(int type) {
    (void)type;
    ++visits;
    return 1;
}

static int check_verify_walks(void) {
    unsigned enabled = 0;
#ifdef TVGC_VERIFY
    enabled = tv_env_first("TVGC_VERIFY_RUN") == '1';
#endif
    tv_gc* donor = tv_gc_init();
    tv_gc* receiver = tv_gc_init();
    CHECK(donor && receiver);
    void* obj = tv_gc_calloc_nogc(donor, sizeof(tv_struct), TV_OBJ_STRUCT);
    CHECK(obj);
    /* Install after allocation so only walks of this one live object count. */
    donor->min_cells = receiver->min_cells = count_visit;
    tvgc_retain_only(donor, &obj, 1);
    CHECK(visits == 2 * enabled);  /* cycle-end and post-retain-only */
#ifdef TVGC_VERIFY
    CHECK(tv_env_set("TVGC_VERIFY_RUN", enabled ? "0" : "1") == 0);
#endif
    tvgc_package pkg;
    tvgc_detach(donor, &pkg);
    CHECK(visits == 3 * enabled);
    CHECK(tvgc_adopt(receiver, &pkg));
    CHECK(visits == 4 * enabled);
    tv_gc_destroy(receiver);
    CHECK(visits == 5 * enabled);
    tv_gc_destroy(donor);
    printf("Automatic heap walks: %u\n", visits);
    return 0;
}

int main(int argc, char** argv) {
    typev_env_init();
    const char* value = argc > 1 ? argv[1] : "0";
    CHECK(value[0] >= '0' && value[0] <= '2' && !value[1]);
    int mode = value[0] - '0';
#ifndef TVGC_VERIFY
    if (mode) {
        fprintf(stderr, "GC stress requires -DTV_TESTING=ON\n");
        return 2;
    }
#endif
    CHECK(tv_env_set("TV_GC_STRESS", value) == 0);
    CHECK(tv_env_set("TV_MESSAGE_POOL", "1") == 0);
    uint32_t code[] = { make_ad(FS_RET, 0, 1) };
    tv_loaded_function fn = { .base = code, .code_size = 1, .max_reg = 1 };
    tv_loaded_program prog = { .functions = &fn, .num_functions = 1 };
    tv_runtime* rt = tv_runtime_create(&prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_worker worker = {0};
    root->core.current_worker = &worker;
    /* A fresh child must see the root's setting even after an environment edit. */
    CHECK(tv_env_set("TV_GC_STRESS", mode ? "0" : "1") == 0);
    tv_process* first = NULL;
    tv_gc* builder = NULL;
    for (int i = 0; i < 2; i++) {
        tv_process* child = tv_process_create(rt, root, 0);
        CHECK(child && (!i || child == first));
        first = child;
        tv_core* core = &child->core;
        core->current_worker = &worker;
        tv_ps_dispatch(&child->packed_state);
        tv_gc* actor = core->gc;
        CHECK(tv_message_begin(core));
        CHECK(core->gc != actor && (!i || core->gc == builder));
        builder = core->gc;
        CHECK(check_allocations(builder, 0) == 0);
        tv_message_abort(core);
        CHECK(core->gc == actor);
        CHECK(check_allocations(actor, mode) == 0);
        handle_completion(child, 0);
        CHECK(worker.process_cache == child);
    }
    root->core.current_worker = NULL;
    tv_process_finalize_struct(rt, NULL, tv_worker_cache_pop(&worker), NULL);
    tv_tl_select_cache_drain();
    tv_runtime_destroy(rt, 1);
    printf("Fresh and recycled actors mode %d, message heaps mode 0\n", mode);
    return check_verify_walks();
}
