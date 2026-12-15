/* Shared mutable globals: the publish path, its atomics, and the death of a
   publisher. Scenarios 1-2 storm MOV_GR/MOV_RG from two threads over the same
   slots -- the TSan lane sees the plain-slot race. Scenarios 3-5 drive the
   publish contract: foreign refusal, pin dedup, and a published object
   surviving its publisher's death, adoption, and the adopter's major. */
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tvgc.h"
#include "../tvgc_core.h"
#include "../tv_adopt.h"

#include "tv_thread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

static int failures = 0;

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            printf("  FAIL: ");                           \
            printf(__VA_ARGS__);                          \
            printf("   [%s:%d]\n", __FILE__, __LINE__);   \
            failures++;                                   \
        }                                                 \
    } while (0)

#define STORM_ITERS 20000

static void build_function(tv_loaded_function* fn,
                           const uint32_t* code, uint32_t code_count) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = code_count;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = 3;
    fn->memory = calloc(code_count, sizeof(uint32_t));
    assert(fn->memory);
    memcpy(fn->memory, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory;
}

enum { FN_IDLE, FN_WRITE_PTR, FN_READ_PTR, FN_WRITE_SCALAR, FN_READ_SCALAR,
       FN_COUNT };

/* Globals: G[0] ptr storm slot, G[1] ptr source slot, G[2] scalar storm slot. */
static tv_loaded_program* create_program(void) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->num_functions = FN_COUNT;
    prog->functions = calloc(FN_COUNT, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = FN_IDLE;
    prog->num_globals = 3;
    prog->n_ptr_globals = 2;

    uint32_t idle[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[FN_IDLE], idle,
                   sizeof(idle)/sizeof(idle[0]));

    uint32_t wp[] = {
        make_ad(MOV_RG, 2, 1),          /* r2 = G[1] (seeded source) */
        make_ad(MOV_RI, 0, 0),
        make_ad(MOV_RI, 1, STORM_ITERS),
        make_ad(MOV_GR, 2, 0),          /* L: G[0] = r2 */
        make_abc(ADD_IU_RI, 0, 0, 1),
        make_abc(LT_U, 0, 1, 0),        /* r0 < r1: skip the exit jump */
        make_aj(JMP, 0, 1),
        make_aj(JMP, 0, -5),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[FN_WRITE_PTR], wp,
                   sizeof(wp)/sizeof(wp[0]));

    uint32_t rp[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(MOV_RI, 1, STORM_ITERS),
        make_ad(MOV_RG, 2, 0),          /* L: r2 = G[0] */
        make_abc(ADD_IU_RI, 0, 0, 1),
        make_abc(LT_U, 0, 1, 0),
        make_aj(JMP, 0, 1),
        make_aj(JMP, 0, -5),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[FN_READ_PTR], rp,
                   sizeof(rp)/sizeof(rp[0]));

    uint32_t ws[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(MOV_RI, 1, STORM_ITERS),
        make_ad(MOV_GR, 0, 2),          /* L: G[2] = r0 */
        make_abc(ADD_IU_RI, 0, 0, 1),
        make_abc(LT_U, 0, 1, 0),
        make_aj(JMP, 0, 1),
        make_aj(JMP, 0, -5),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[FN_WRITE_SCALAR], ws,
                   sizeof(ws)/sizeof(ws[0]));

    uint32_t rs[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(MOV_RI, 1, STORM_ITERS),
        make_ad(MOV_RG, 2, 2),          /* L: r2 = G[2] */
        make_abc(ADD_IU_RI, 0, 0, 1),
        make_abc(LT_U, 0, 1, 0),
        make_aj(JMP, 0, 1),
        make_aj(JMP, 0, -5),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[FN_READ_SCALAR], rs,
                   sizeof(rs)/sizeof(rs[0]));

    return prog;
}

static void free_program(tv_loaded_program* prog) {
    for (int i = 0; i < FN_COUNT; i++) free(prog->functions[i].memory);
    free(prog->functions);
    free(prog);
}

static void* run_core(void* arg) {
    tv_core* core = (tv_core*)arg;
    int rc;
    while ((rc = tv_core_run(core)) == TV_PREEMPT)
        ;
    return (void*)(intptr_t)rc;
}

static void complete_scalar(tv_process* p, uint64_t v) {
    p->result.u64 = v;
    p->result_is_ptr = 0;
    p->result_is_null = 0;
    tv_ps_dispatch(&p->packed_state);
    handle_completion(p, 0);
}

int main(void) {
    printf("Type-V — shared globals publish contract\n\n");
    tv_loaded_program* prog = create_program();
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;

    printf("1. two processes storm a pointer global (TSan lane: no report)\n");
    {
        tv_process* w = tv_process_create(rt, root, FN_WRITE_PTR);
        tv_process* r = tv_process_create(rt, root, FN_READ_PTR);
        CHECK(w && r, "storm processes not created");

        void* obj = tv_gc_alloc(w->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj != NULL, "source object allocation failed");
        memset((char*)obj + 8, 0, 40);
        CHECK(tv_global_publish(&w->core, 1, (uint64_t)(uintptr_t)obj) == 1,
              "seeding G[1] failed");

        tv_thread_t tw, tr;
        tv_thread_create(&tw, run_core, &w->core, 0);
        tv_thread_create(&tr, run_core, &r->core, 0);
        void* rcw; void* rcr;
        tv_thread_join(tw, &rcw);
        tv_thread_join(tr, &rcr);
        CHECK((intptr_t)rcw == 0 && (intptr_t)rcr == 0,
              "storm runs failed (w=%d r=%d)", (int)(intptr_t)rcw,
              (int)(intptr_t)rcr);
        CHECK(root->core.G[0] == (uint64_t)(uintptr_t)obj,
              "the published pointer did not land");

        complete_scalar(r, 0);
        complete_scalar(w, 0);
        tv_obj_header* h = (tv_obj_header*)obj;
        CHECK(h->type == TV_OBJ_ARRAY,
              "published object unreadable after the writer's death");
        tv_check_pending_adoption(&root->core);
    }

    printf("2. two processes storm a scalar global (TSan lane: no report)\n");
    {
        tv_process* w = tv_process_create(rt, root, FN_WRITE_SCALAR);
        tv_process* r = tv_process_create(rt, root, FN_READ_SCALAR);
        CHECK(w && r, "storm processes not created");

        tv_thread_t tw, tr;
        tv_thread_create(&tw, run_core, &w->core, 0);
        tv_thread_create(&tr, run_core, &r->core, 0);
        void* rcw; void* rcr;
        tv_thread_join(tw, &rcw);
        tv_thread_join(tr, &rcr);
        CHECK((intptr_t)rcw == 0 && (intptr_t)rcr == 0,
              "storm runs failed (w=%d r=%d)", (int)(intptr_t)rcw,
              (int)(intptr_t)rcr);
        CHECK(root->core.G[2] == STORM_ITERS - 1,
              "scalar storm lost the last write (G[2]=%llu)",
              (unsigned long long)root->core.G[2]);

        complete_scalar(r, 0);
        complete_scalar(w, 0);
    }

    printf("3. publishing a foreign object is refused\n");
    {
        tv_process* c = tv_process_create(rt, root, FN_IDLE);
        void* mine    = tv_gc_alloc(c->core.gc, 48, TV_OBJ_ARRAY);
        void* foreign = tv_gc_alloc(root->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(mine && foreign, "allocation failed");
        memset((char*)mine + 8, 0, 40);
        memset((char*)foreign + 8, 0, 40);

        CHECK(tv_global_publish(&c->core, 0, (uint64_t)(uintptr_t)mine) == 1,
              "publishing an owned object failed");
        int ret = tv_global_publish(&c->core, 0, (uint64_t)(uintptr_t)foreign);
        CHECK(ret == -1, "foreign publish returned %d, expected refusal", ret);
        CHECK(root->core.G[0] == (uint64_t)(uintptr_t)mine,
              "the refused publish overwrote the slot");
        CHECK(tv_global_publish(&c->core, 0, 0) == 1,
              "publishing null failed");
        complete_scalar(c, 0);
        tv_check_pending_adoption(&root->core);
    }

    printf("4. republishing the same object pins it once\n");
    {
        tv_process* c = tv_process_create(rt, root, FN_IDLE);
        void* obj = tv_gc_alloc(c->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj != NULL, "allocation failed");
        memset((char*)obj + 8, 0, 40);

        uint32_t before = c->core.gc->imm_count;
        for (int i = 0; i < 1000; i++)
            CHECK(tv_global_publish(&c->core, 0,
                                    (uint64_t)(uintptr_t)obj) == 1,
                  "republish %d failed", i);
        uint32_t after = c->core.gc->imm_count;
        CHECK(after == before + 1,
              "1000 republishes pinned %u times, expected 1", after - before);
        CHECK(tv_global_publish(&c->core, 0, 0) == 1, "clearing G[0] failed");
        complete_scalar(c, 0);
        tv_check_pending_adoption(&root->core);
    }

    printf("5. a publisher whose parent died first hands its heap to the nearest living ancestor\n");
    {
        /* parent dies first; the publisher completes with a live child;
           its heap goes up to the root, which is still alive */
        tv_process* a = tv_process_create(rt, root, FN_IDLE);
        tv_process* m = tv_process_create(rt, a, FN_IDLE);
        tv_process* c = tv_process_create(rt, m, FN_IDLE);
        CHECK(a && m && c, "chain processes not created");

        void* obj = tv_gc_alloc(m->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj != NULL, "allocation failed");
        memset((char*)obj + 8, 0, 40);
        CHECK(tv_global_publish(&m->core, 0, (uint64_t)(uintptr_t)obj) == 1,
              "publish failed");

        complete_scalar(a, 0);   /* parent dies first */
        complete_scalar(m, 0);   /* orphan with live child: gc untouched */

        tvgc_arena* ar = (tvgc_arena*)tvgc_arena_of(obj);
        CHECK(atomic_load_explicit(&ar->magic, memory_order_relaxed)
                  == TVGC_ARENA_MAGIC,
              "the publisher's completion should not free its heap");

        complete_scalar(c, 0);   /* last child releases: finalize runs */

        CHECK(atomic_load_explicit(&ar->magic, memory_order_relaxed)
                  == TVGC_ARENA_MAGIC,
              "the last child's end freed the published arena");
        CHECK(atomic_load_explicit(&root->core.adoption_queue,
                                   memory_order_acquire) != NULL,
              "the publisher's heap did not reach the living ancestor");
        tv_obj_header* h = (tv_obj_header*)obj;
        CHECK(h->type == TV_OBJ_ARRAY, "published object unreadable after park");
        CHECK(tv_global_publish(&root->core, 0, 0) == 1, "clearing G[0] failed");
        tv_check_pending_adoption(&root->core);
    }

    printf("6. a published object survives its publisher's death\n");
    {
        tv_process* c = tv_process_create(rt, root, FN_IDLE);
        void* obj = tv_gc_alloc(c->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj != NULL, "allocation failed");
        memset((char*)obj + 8, 0, 40);
        CHECK(tv_global_publish(&c->core, 0, (uint64_t)(uintptr_t)obj) == 1,
              "publish failed");

        complete_scalar(c, 0);

        /* the cage keeps dead arenas mapped; the zeroed magic is the free's witness */
        tvgc_arena* ar = (tvgc_arena*)tvgc_arena_of(obj);
        CHECK(atomic_load_explicit(&ar->magic, memory_order_relaxed)
                  == TVGC_ARENA_MAGIC,
              "the publisher's death returned the published arena to the cage");

        tv_obj_header* h = (tv_obj_header*)obj;
        CHECK(h->type == TV_OBJ_ARRAY,
              "published object freed by the publisher's death");

        tv_check_pending_adoption(&root->core);
        CHECK(h->type == TV_OBJ_ARRAY,
              "published object lost in adoption");
        CHECK(root->core.G[0] == (uint64_t)(uintptr_t)obj,
              "the slot changed across the death");

        tvgc_collect_now(root->core.gc);
        CHECK(h->type == TV_OBJ_ARRAY,
              "published object collected by the adopter's major");
    }

    printf("7. a published object survives relay through a scalar-exit middle\n");
    {
        /* the publisher's flag dies with it; the pin reaches the middle by adoption */
        tv_process* m = tv_process_create(rt, root, FN_IDLE);
        tv_process* s = tv_process_create(rt, m, FN_IDLE);
        CHECK(m && s, "relay processes not created");

        /* the middle owns an arena, so its death takes the pre-drain
           (adopting the package) rather than the no-heap forward */
        void* own = tv_gc_alloc(m->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(own != NULL, "middle allocation failed");
        memset((char*)own + 8, 0, 40);

        void* obj = tv_gc_alloc(s->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj != NULL, "allocation failed");
        memset((char*)obj + 8, 0, 40);
        CHECK(tv_global_publish(&s->core, 0, (uint64_t)(uintptr_t)obj) == 1,
              "publish failed");

        complete_scalar(s, 0);   /* publisher dies: package onto m */
        complete_scalar(m, 0);   /* middle adopts it, then exits scalar */

        tvgc_arena* ar = (tvgc_arena*)tvgc_arena_of(obj);
        CHECK(atomic_load_explicit(&ar->magic, memory_order_relaxed)
                  == TVGC_ARENA_MAGIC,
              "the middle's scalar exit wiped the adopted published arena");

        tv_check_pending_adoption(&root->core);
        tvgc_collect_now(root->core.gc);
        tv_obj_header* h = (tv_obj_header*)obj;
        CHECK(h->type == TV_OBJ_ARRAY,
              "published object lost through the relay");
    }

    tv_runtime_destroy(rt, 0);
    free_program(prog);

    if (failures) {
        printf("\n%d FAILURE(S)\n", failures);
        return 1;
    }
    printf("\nall green\n");
    return 0;
}
