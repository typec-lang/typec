/* Regression: a dying middle must forward queued packages to the live
   grandparent. Drives handle_completion directly. */
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tvgc.h"
#include "../tvgc_asan.h"
#include "../tv_export.h"
#include "../tv_share_san.h"
#include "../tv_diagnostics.h"
#include "../tv_adopt.h"
#include "gc_stress.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

void tvgc_vm_finalize(tv_gc* gc, void* obj);

static int failures = 0;

static void count_dealloc(void* p) { (*(int*)p)++; }

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            printf("  FAIL: ");                           \
            printf(__VA_ARGS__);                          \
            printf("   [%s:%d]\n", __FILE__, __LINE__);   \
            failures++;                                   \
        }                                                 \
    } while (0)

static void build_function(tv_loaded_function* fn,
                           const uint32_t* code, uint32_t code_count) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = code_count;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = 1;
    fn->memory = calloc(code_count, sizeof(uint32_t));
    assert(fn->memory);
    memcpy(fn->memory, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory;
}

static tv_loaded_program* create_min_program(void) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = 0;
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], code, sizeof(code)/sizeof(code[0]));
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    free(prog->functions[0].memory);
    free(prog->functions);
    free(prog);
}

static int handles_finalized, foreign_arrays_finalized;

static void observe_result_finalizer(tv_gc* gc, void* obj) {
    switch (((tv_obj_header*)obj)->type) {
        case TV_OBJ_PROC_HANDLE: handles_finalized++; break;
        case TV_OBJ_ARRAY: foreign_arrays_finalized++; break;
    }
    tvgc_vm_finalize(gc, obj);
}

static void collect_major(tv_process* proc) {
    proc->core.gc->is_major = 1;
    tvgc_collect_now(proc->core.gc);
}

static void check_frozen_array_free(tv_runtime* rt, tv_process* root) {
    tv_process* owner = tv_process_create(rt, root, 0);
    tv_process* reader = tv_process_create(rt, root, 0);
    CHECK(owner && reader, "frozen array fixture processes missing");
    if (!owner || !reader) return;
    tv_gc* gc = owner->core.gc;
    int whole = tv_arr_cache_class(64 * 8), visible = tv_arr_cache_class(4 * 8);
    uint32_t live = atomic_load(&rt->live_count);
    for (int given_up = 0; given_up < 2; given_up++) {
        int64_t start = gc->ext_cells;
        uint32_t whole_before = gc->arr_data_cache[whole].count, visible_before = gc->arr_data_cache[visible].count;
        tv_array* a = tv_gc_calloc_nogc(gc, sizeof *a, TV_OBJ_ARRAY);
        CHECK(a, "frozen array allocation failed");
        if (!a) return;
        a->esize = 8;
        a->len = 4;
        a->cap = 64;
        a->data = tv_arr_data_zalloc(gc, 64 * 8);
        CHECK(a->data && tvgc_register_finalizer(gc, a), "frozen array payload or finalizer missing");
        if (given_up) tv_san_publish(&owner->core, a, NULL);
        else tv_san_share(&owner->core, reader, a, NULL);
        CHECK(a->header._shared && a->cap == 4 && a->_pad_ext == 1, "array not frozen with its room saved (%s)",
              given_up ? "global" : "spawn");
        if (given_up) {
            atomic_store(&rt->live_count, 1);
            tv_guard_shape(&owner->core, a, "an array (test)", NULL);
            atomic_store(&rt->live_count, live);
            CHECK(a->header._shared && !a->_pad_ext, "a global changed while one process lives must stay frozen and give up its room");
        }
        collect_major(owner);
        CHECK(gc->ext_cells == start, "%s: ext_cells %lld after the frozen array died, expected %lld",
              given_up ? "room given up" : "died frozen", (long long)gc->ext_cells, (long long)start);
        if (!given_up)
            CHECK(gc->arr_data_cache[whole].count == whole_before + 1 && gc->arr_data_cache[visible].count == visible_before,
                  "a buffer of 64 slots was filed under the wrong size");
    }
    tv_san_end(reader, TV_RUN_OK);
    tv_san_end(owner, TV_RUN_OK);
    tv_process_destroy(rt, NULL, reader);
    tv_process_destroy(rt, NULL, owner);
}

static void check_result_branch(tv_runtime* rt, tv_process* root) {
    tv_process* owner = tv_process_create(rt, root, 0);
    tv_process* maker = tv_process_create(rt, root, 0);
    tv_process* waiter = tv_process_create(rt, root, 0);
    tv_process* reader = tv_process_create(rt, root, 0);
    CHECK(owner && maker && waiter && reader, "result fixture processes missing");
    if (!owner || !maker || !waiter || !reader) return;

    tv_array* foreign = tv_gc_calloc_nogc(owner->core.gc, sizeof *foreign, TV_OBJ_ARRAY);
    tv_array* local = tv_gc_calloc_nogc(maker->core.gc, sizeof *local, TV_OBJ_ARRAY);
    tv_array* pair = tv_gc_calloc_nogc(maker->core.gc, sizeof *pair + 2 * sizeof(void*), TV_OBJ_ARRAY_PTR);
    tv_proc_wrapper* handle = tv_gc_calloc_nogc(waiter->core.gc, sizeof *handle, TV_OBJ_PROC_HANDLE);
    CHECK(foreign && local && pair && handle, "result fixture allocation failed");
    if (!foreign || !local || !pair || !handle) return;
    foreign->esize = local->esize = 1;
    pair->isptr = 1;
    pair->esize = sizeof(void*);
    pair->len = pair->cap = 2;
    pair->data = (uint8_t*)(pair + 1);
    ((void**)pair->data)[0] = local;
    ((void**)pair->data)[1] = foreign;

    owner->core.gc->finalize = waiter->core.gc->finalize = observe_result_finalizer;
    CHECK(tvgc_register_finalizer(owner->core.gc, foreign), "foreign finalizer missing");
    CHECK(tvgc_register_finalizer(waiter->core.gc, handle), "handle finalizer missing");

    uint32_t pin = tv_export_alloc(&owner->export_table, foreign);
    CHECK(pin, "foreign export missing");
    if (!pin) return;
    tv_foreign_ref_add(maker, foreign, owner->pid, pin);
    tv_san_share(&owner->core, maker, foreign, NULL);
    CHECK(foreign->header._shared, "foreign branch was not shared");
    maker->wrapper = handle;
    maker->result.ptr = (uintptr_t)pair;
    maker->result_is_ptr = 1;
    maker->result_is_null = 0;
    tv_san_end(maker, TV_RUN_OK);
    CHECK(handle->guard_gift && !handle->guard_pure && local->header._shared,
          "expected a mixed result with a guarded local branch");
    handle->result = maker->result;
    handle->result_is_ptr = 1;
    atomic_store(&handle->state, TV_PROC_WRAPPER_COMPLETED);
    tv_guard_result(&waiter->core, pair, NULL, handle, handle->guard_pure);

    uint32_t keep = tv_export_alloc(&maker->export_table, local);
    CHECK(keep, "local export missing");
    if (!keep) return;
    uint32_t generation = tv_export_handle_generation(&maker->export_table, keep);
    maker->wrapper = NULL;
    maker->result.ptr = 0;
    maker->result_is_ptr = 0;
    collect_major(waiter);
    CHECK(handles_finalized == 1, "expected one collected handle");
    collect_major(owner);
    CHECK(!foreign_arrays_finalized && tv_export_live_count(&owner->export_table) == 1,
          "foreign branch must survive while exported");
    collect_major(maker);
    CHECK(!maker->num_foreign_refs && !tv_export_live_count(&owner->export_table),
          "collecting the pair must release its foreign export");
    collect_major(owner);
    CHECK(foreign_arrays_finalized == 1, "expected one collected foreign array");

    if (handles_finalized == 1 && foreign_arrays_finalized == 1) {
        TVGC_POISON(foreign, sizeof *foreign);
        tv_guard_result(&reader->core, local, NULL, NULL, 0);
        TVGC_UNPOISON(foreign, sizeof *foreign);
        CHECK(reader->guard_reader && local->header._shared,
              "fresh reader did not join through the surviving branch");
    }
    tv_export_release(&maker->export_table, keep, generation);
    tv_san_end(reader, TV_RUN_OK);
    tv_san_end(waiter, TV_RUN_OK);
    tv_san_end(owner, TV_RUN_OK);
    tv_process_destroy(rt, NULL, reader);
    tv_process_destroy(rt, NULL, waiter);
    tv_process_destroy(rt, NULL, maker);
    tv_process_destroy(rt, NULL, owner);
}

enum { reuse_rounds = 513 };
typedef struct {
    tv_pid_table table;
    _Atomic unsigned ready, errors, reuses;
} guard_race;

static void* race_guard_slot(void* arg) {
    guard_race* race = arg;
    tv_pid_table* t = &race->table;
    tv_process p = {0};
    for (unsigned round = 1; round <= reuse_rounds; round++) {
        atomic_fetch_add(&race->ready, 1);
        while (atomic_load(&race->ready) < 2 * round) tv_thread_yield();
        p.pid = tv_pid_table_alloc(t, &p);
        _Atomic uint64_t* word = &t->guard_ended[p.pid];
        uint64_t prior = atomic_load(word);
        if (p.pid == 0 && prior) atomic_fetch_add(&race->reuses, 1);
        if (prior + 1 != p.guard_generation || tv_guard_ended_get(p.guard_generation, word) ||
            (prior && !tv_guard_ended_get(prior, word)))
            atomic_fetch_add(&race->errors, 1);
        tv_guard_ended_set(p.guard_generation, word);
        if (atomic_load(word) != p.guard_generation) atomic_fetch_add(&race->errors, 1);
        tv_pid_table_on_death(t, p.pid, p.pid, p.pid_gen, 0);
        tv_pid_table_forget(t, &p);
        if (p.pid == 0) tv_pid_entry_maybe_recycle(t, p.pid);
    }
    return NULL;
}

/* Force one rollover while the root still occupies its slot. */
static void check_reversed_owner(tv_runtime* rt, tv_process* root) {
    uint64_t previous = 0;
    uint32_t slot = 1;
    atomic_store(&rt->pid_table.entries[slot].guard_generation, rt->pid_table.public_rows - 1);
    for (unsigned i = 0; i < 2; ++i) {
        tv_process* owner = tv_process_create(rt, root, 0);
        if (!owner) abort();
        if (i == 1) {
            CHECK(owner->pid == slot && owner->public_pid < previous, "expected reversed slot reuse");
            tv_proc_wrapper handle = { .pid = owner->pid, .public_pid = owner->public_pid,
                                       .guard_generation = owner->guard_generation };
            tv_array* capture = tv_gc_calloc_nogc(root->core.gc, sizeof *capture, TV_OBJ_ARRAY);
            capture->esize = 8;
            tv_san_share_owner(&root->core, &handle, capture, NULL);
            CHECK(capture->header._shared, "live owner lost its capture after PID reversal");
        }
        slot = owner->pid;
        previous = owner->public_pid;
        tv_ps_dispatch(&owner->packed_state);
        handle_completion(owner, TV_RUN_OK);
    }
}

/* The owner can finish before the starter marks its captures. */
static void check_late_owner(tv_runtime* rt, tv_process* root) {
    tv_process* owner = tv_process_create(rt, root, 0);
    CHECK(owner, "could not create the shared owner");
    if (!owner) return;
    tv_channel mailbox = {0};
    tv_proc_wrapper handle = { .pid = owner->pid, .public_pid = owner->public_pid, .guard_generation = owner->guard_generation };
    atomic_store(&owner->owned_mb, &mailbox);
    tv_san_end(owner, TV_RUN_ERROR);
    CHECK(tv_guard_ended_get(handle.guard_generation, &rt->pid_table.guard_ended[handle.pid]),
          "owner end missing from the slot before destruction");
    atomic_store(&owner->owned_mb, NULL);

    tv_array* capture = tv_gc_calloc_nogc(root->core.gc, sizeof *capture, TV_OBJ_ARRAY);
    capture->esize = 8;
    tv_san_share_owner(&root->core, &handle, capture, NULL);
    CHECK(!capture->header._shared, "ended owner received a gift");
    TV_SAN_CHECK(tv_san_write(&root->core, capture, "a late capture", NULL));
    tv_ps_dispatch(&owner->packed_state);
    handle_completion(owner, TV_RUN_ERROR);
}

static void check_guard_reuse_race(void) {
    guard_race race = {0};
    /* Only slot zero returns to the free list. Allow one fresh slot per round. */
    tv_pid_table_init(&race.table, reuse_rounds + 1);
    tv_thread_t a, b;
    if (tv_thread_create(&a, race_guard_slot, &race, 0) ||
        tv_thread_create(&b, race_guard_slot, &race, 0)) abort();
    tv_thread_join(a, NULL);
    tv_thread_join(b, NULL);
    CHECK(atomic_load(&race.reuses) >= 512, "too few slot zero reuses");
    CHECK(!atomic_load(&race.errors), "slot generations out of order or wrong guard mark");
    tv_pid_table_destroy(&race.table);
}

typedef struct {
    tv_gc* gc;
    tvgc_arena* arena;
    _Atomic int walked;
    size_t binned;
} foreign_sweep;

static void* sweep_foreign(void* arg) {
    foreign_sweep* s = arg;
    while (!atomic_load_explicit(&s->walked, memory_order_relaxed)) tv_thread_yield();
    s->gc->is_major = 1;
    tvgc_collect_now(s->gc);
    s->binned = tvgc_scavenge(s->arena, TVGC_ARENA_CELLS);
    return NULL;
}

static void check_foreign_sweep(tv_runtime* rt, tv_process* root) {
    tv_process* owner = tv_process_create(rt, root, 0);
    tv_process* reader = tv_process_create(rt, root, 0);
    if (!owner || !reader) abort();
    tv_gc* gc = owner->core.gc;
    tv_class* dead = tv_gc_calloc_nogc(gc, sizeof *dead, TV_OBJ_CLASS);
    tv_class* keep = tv_gc_calloc_nogc(gc, sizeof *keep, TV_OBJ_CLASS);
    if (!dead || !keep || !tvgc_note_immortal(gc, keep)) abort();
    foreign_sweep s = { .gc = gc, .arena = tvgc_arena_of(dead) };
    tv_reg scalar = { .u64 = (uintptr_t)dead };
    tv_coroutine* co = tv_gc_calloc_nogc(root->core.gc, sizeof *co, TV_OBJ_COROUTINE);
    tv_closure* cl = tv_gc_calloc_nogc(root->core.gc, sizeof *cl, TV_OBJ_CLOSURE);
    if (!co || !cl) abort();
    co->state = TV_COROUTINE_SUSPENDED;
    co->regfile.regs = &scalar;
    co->regfile.capacity = 1;
    co->closure = cl;
    cl->ups = &scalar;
    cl->envsize = 1;

    tv_thread_t thread;
    if (tv_thread_create(&thread, sweep_foreign, &s, 0)) abort();
    tv_san_share(&root->core, TV_SAN_ON ? reader : root, co, NULL);
    atomic_store_explicit(&s.walked, 1, memory_order_relaxed);
    tv_thread_join(thread, NULL);
    CHECK(s.binned > 0, "collector did not reclaim the foreign cell");
    co->regfile.regs = NULL;
    cl->ups = NULL;
    tv_san_end(reader, TV_RUN_OK);
}

typedef struct {
    tv_gc* gc;
    _Atomic int done;
    _Atomic unsigned cycles;
} foreign_mark;

static void* mark_foreign(void* arg) {
    foreign_mark* m = arg;
    while (!atomic_load_explicit(&m->done, memory_order_relaxed)) {
        m->gc->is_major = 1;
        tvgc_collect_now(m->gc);
        atomic_fetch_add_explicit(&m->cycles, 1, memory_order_relaxed);
    }
    return NULL;
}

static void check_foreign_mark(tv_runtime* rt, tv_process* root) {
    tv_process* owner = tv_process_create(rt, root, 0);
    tv_process* reader = tv_process_create(rt, root, 0);
    if (!owner || !reader) abort();
    tv_gc* gc = owner->core.gc;
    tv_array* inner = tv_gc_calloc_nogc(gc, sizeof *inner, TV_OBJ_ARRAY_PTR);
    if (!inner || !tvgc_note_immortal(gc, inner)) abort();
    inner->isptr = 1;
    inner->esize = sizeof(void*);
    tv_san_share(&owner->core, root, inner, NULL);
    CHECK(tvgc_is_gray(inner), "the owner's array was not born gray");

    foreign_mark m = { .gc = gc };
    tv_thread_t thread;
    if (tv_thread_create(&thread, mark_foreign, &m, 0)) abort();
    unsigned walks = 0, frozen = 0;
    while (walks < 64 || atomic_load_explicit(&m.cycles, memory_order_relaxed) < 8) {
        tv_array* outer = tv_gc_calloc_nogc(root->core.gc, sizeof *outer + sizeof(void*), TV_OBJ_ARRAY_PTR);
        if (!outer) abort();
        outer->isptr = 1;
        outer->esize = sizeof(void*);
        outer->len = outer->cap = 1;
        outer->data = (uint8_t*)(outer + 1);
        ((void**)outer->data)[0] = inner;
        tv_san_share(&root->core, reader, outer, NULL);
        frozen += outer->header._shared;
        walks++;
    }
    atomic_store_explicit(&m.done, 1, memory_order_relaxed);
    tv_thread_join(thread, NULL);
    CHECK(atomic_load(&m.cycles) >= 8 && !tvgc_is_gray(inner), "the owner's collector did not traverse its array");
    if (tv_guard_on) CHECK(frozen == walks && inner->header._shared, "the walks did not freeze their roots and join the owner's gift");
    tv_san_end(reader, TV_RUN_OK);
    tv_san_end(owner, TV_RUN_OK);
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--diagnostics")) return tv_print_diagnostics();
    if (test_gc_stress() < 0) return 2;
    printf("Type-V — death rows forward the adoption queue\n\n");
    tv_loaded_program* prog = create_min_program();
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;

    if (argc == 2 && strcmp(argv[1], "--foreign-sweep") == 0) {
        check_foreign_sweep(rt, root);
        tv_runtime_destroy(rt, 1);
        free_program(prog);
        return failures ? 1 : 0;
    }

    if (argc == 2 && strcmp(argv[1], "--foreign-mark") == 0) {
        check_foreign_mark(rt, root);
        tv_runtime_destroy(rt, 1);
        free_program(prog);
        return failures ? 1 : 0;
    }

    if (argc == 2 && strcmp(argv[1], "--result-cover") == 0) {
        CHECK(tv_guard_on, "result cover requires the share guard");
        if (tv_guard_on) check_result_branch(rt, root);
        tv_runtime_destroy(rt, 1);
        free_program(prog);
        puts(failures ? "FAILED" : "Result cover passed");
        return failures ? 1 : 0;
    }

    /* Start before the first child claims slot 1. */
    if (tv_guard_on) check_reversed_owner(rt, root);

    printf("1. heapless middle dies while its parent lives: the packages travel\n");
    tv_process* mid     = tv_process_create(rt, root, 0);
    tv_process* grand_a = tv_process_create(rt, mid, 0);
    tv_process* grand_b = tv_process_create(rt, mid, 0);

    /* Each grandchild owns one exported object, so each death detaches a
       table-carrying package onto the middle's queue — two nodes to merge. */
    void* obj_a = tv_gc_alloc(grand_a->core.gc, 48, TV_OBJ_ARRAY);
    void* obj_b = tv_gc_alloc(grand_b->core.gc, 48, TV_OBJ_ARRAY);
    CHECK(obj_a != NULL && obj_b != NULL, "grandchild allocation failed");
    if (obj_a) memset((char*)obj_a + 8, 0, 40);
    if (obj_b) memset((char*)obj_b + 8, 0, 40);
    CHECK(tv_export_alloc(&grand_a->export_table, obj_a) != 0, "export a failed");
    CHECK(tv_export_alloc(&grand_b->export_table, obj_b) != 0, "export b failed");

    grand_a->result.u64 = 7;
    grand_a->result_is_ptr = 0;
    grand_a->result_is_null = 0;
    tv_ps_dispatch(&grand_a->packed_state);
    handle_completion(grand_a, 0);
    grand_b->result.u64 = 8;
    grand_b->result_is_ptr = 0;
    grand_b->result_is_null = 0;
    tv_ps_dispatch(&grand_b->packed_state);
    handle_completion(grand_b, 0);

    CHECK(atomic_load_explicit(&mid->core.adoption_queue,
                               memory_order_acquire) != NULL,
          "grandchild packages did not queue on the middle");

    mid->result.u64 = 1;
    mid->result_is_ptr = 0;
    mid->result_is_null = 0;
    tv_ps_dispatch(&mid->packed_state);
    handle_completion(mid, 0);

    tv_pending_adopt_data* pkg = atomic_exchange_explicit(
        &root->core.adoption_queue, NULL, memory_order_acquire);
    CHECK(pkg != NULL,
          "the middle's death destroyed the packages instead of forwarding them");
    if (pkg) {
        CHECK(pkg->next == NULL, "expected one merged package");
        CHECK(pkg->adopted_export_tables_count == 2,
              "export tables did not travel (%u tables)",
              pkg->adopted_export_tables_count);
        CHECK(pkg->pkg.arena_count == 2,
              "arenas did not travel (%u arenas)", pkg->pkg.arena_count);
        tv_obj_header* ha = (tv_obj_header*)obj_a;
        tv_obj_header* hb = (tv_obj_header*)obj_b;
        CHECK(ha->type == TV_OBJ_ARRAY && hb->type == TV_OBJ_ARRAY,
              "exported objects unreadable after forwarding");
        tv_pg_destroy_adopt_package(pkg, rt);
        printf("   ok — one merged package reached the grandparent, both tables aboard\n");
    }

    printf("2. the scalar-exit row forwards through the same helper\n");
    tv_process* mid2   = tv_process_create(rt, root, 0);
    tv_process* grand2 = tv_process_create(rt, mid2, 0);

    /* The middle owns an arena, so the pre-drain adopts the tableless package
       and the scalar-exit row's forward call sees an empty queue. */
    void* own  = tv_gc_alloc(mid2->core.gc, 48, TV_OBJ_ARRAY);
    void* obj2 = tv_gc_alloc(grand2->core.gc, 48, TV_OBJ_ARRAY);
    CHECK(own != NULL && obj2 != NULL, "allocation failed");
    if (own)  memset((char*)own + 8, 0, 40);
    if (obj2) memset((char*)obj2 + 8, 0, 40);

    grand2->result.ptr = (uintptr_t)obj2;
    grand2->result_is_ptr = 1;
    grand2->result_is_null = 0;
    grand2->features |= TV_FEAT_RESULT_IS_PTR;
    tv_ps_dispatch(&grand2->packed_state);
    handle_completion(grand2, 0);
    CHECK(atomic_load_explicit(&mid2->core.adoption_queue,
                               memory_order_acquire) != NULL,
          "tableless package did not queue on the middle");

    mid2->result.u64 = 2;
    mid2->result_is_ptr = 0;
    mid2->result_is_null = 0;
    tv_ps_dispatch(&mid2->packed_state);
    handle_completion(mid2, 0);
    CHECK(atomic_load_explicit(&root->core.adoption_queue,
                               memory_order_acquire) == NULL,
          "scalar-exit row forwarded an empty queue as a package");
    printf("   ok — pre-drain adopted the freight and the row exited clean\n");

    printf("3. a retired pid returns through the free list\n");
    enum { lives = 512 };
    uint64_t retired[lives];
    uint32_t slot = 0;
    _Atomic uint64_t* word = NULL;
    for (unsigned i = 0; i < lives; i++) {
        tv_process* leaf = tv_process_create(rt, root, 0);
        if (!i) { slot = leaf->pid; word = &rt->pid_table.guard_ended[slot]; }
        CHECK(leaf->pid == slot, "retired slot %u was not recycled (got %u)", slot, leaf->pid);
        retired[i] = leaf->guard_generation;
        if (tv_guard_on) {
            for (unsigned j = 0; j < i; j++)
                CHECK(tv_guard_ended_get(retired[j], word), "reader %u revived on reuse %u", j, i);
            if (i) {
                CHECK(retired[i] > retired[i - 1], "guard generation went backwards on reuse %u", i);
                CHECK(atomic_load(word) == retired[i - 1], "creation changed the mark on reuse %u", i);
            }
            CHECK(!tv_guard_ended_get(retired[i], word), "live reader %u marked ended", i);
        }
        leaf->result.u64 = i;
        leaf->result_is_ptr = 0;
        leaf->result_is_null = 0;
        tv_ps_dispatch(&leaf->packed_state);
        if (tv_guard_on && (i & 1)) {
            tv_san_end(leaf, TV_RUN_OK);
            CHECK(atomic_load(&rt->pid_table.entries[slot].proc) == leaf,
                  "early guard end released slot %u", slot);
            CHECK(atomic_load(word) == retired[i], "early end missed reader %u", i);
        }
        handle_completion(leaf, 0);
        if (tv_guard_on)
            CHECK(atomic_load(word) == retired[i], "reader %u missing after completion", i);
    }
    printf("   ok — slot %u served %u processes\n", slot, (unsigned)lives);

    check_guard_reuse_race();
    check_late_owner(rt, root);

    printf("4. the foreign-ref index engages, grows, rebuilds and drops\n");
    tv_process* holder = tv_process_create(rt, root, 0);
    void* objs[50];
    for (int i = 0; i < 50; i++) {
        objs[i] = tv_gc_alloc(root->core.gc, 48, TV_OBJ_ARRAY);
        memset((char*)objs[i] + 8, 0, 40);
        uint32_t eh = tv_export_alloc(&root->export_table, objs[i]);
        tv_foreign_ref_add(holder, objs[i], root->pid, eh);
    }
    CHECK(holder->num_foreign_refs == 50, "adds lost (%u refs)",
          holder->num_foreign_refs);
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    CHECK(holder->foreign_ref_index == NULL, "index built before lookup demand");
#else
    CHECK(holder->foreign_ref_index != NULL, "index did not engage at 50 refs");
#endif
    for (int i = 0; i < 50; i += 2) tv_foreign_ref_mark_seen(holder, objs[i]);
    CHECK(holder->foreign_ref_index != NULL, "repeated lookups did not build the index");
    int wrong = 0;
    for (int i = 0; i < 50; i++)
        if (holder->foreign_refs[i].seen != (i % 2 == 0 ? 1 : 0)) wrong++;
    CHECK(wrong == 0, "%d seen flags wrong through the grown index", wrong);
    tv_foreign_ref_mark_seen(holder, (void*)&wrong);
    tv_foreign_ref_sweep(holder, rt);
    CHECK(holder->num_foreign_refs == 25, "sweep kept %u, expected 25",
          holder->num_foreign_refs);
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    CHECK(holder->foreign_ref_index == NULL && holder->foreign_ref_scan_work == 0,
          "compaction did not reset the demand index");
#else
    CHECK(holder->foreign_ref_index != NULL,
          "index dropped though 25 refs stay above the threshold");
#endif
    for (uint32_t i = 0; i < holder->num_foreign_refs; i++)
        holder->foreign_refs[i].seen = 0;
    for (int i = 0; i < 20; i += 2) tv_foreign_ref_mark_seen(holder, objs[i]);
    tv_foreign_ref_sweep(holder, rt);
    CHECK(holder->num_foreign_refs == 10, "second sweep kept %u, expected 10",
          holder->num_foreign_refs);
    CHECK(holder->foreign_ref_index == NULL,
          "index not dropped once under the threshold");
    for (uint32_t i = 0; i < holder->num_foreign_refs; i++)
        holder->foreign_refs[i].seen = 0;
    for (int i = 0; i < 20; i += 2) tv_foreign_ref_mark_seen(holder, objs[i]);
    int seen2 = 0;
    for (uint32_t i = 0; i < holder->num_foreign_refs; i++)
        seen2 += holder->foreign_refs[i].seen;
    CHECK(seen2 == 10, "linear fallback saw %d of 10", seen2);
    tv_foreign_ref_add(holder, objs[0], root->pid,
                       tv_export_alloc(&root->export_table, objs[0]));
    tv_foreign_ref_mark_seen(holder, objs[0]);
    CHECK(holder->foreign_refs[0].seen == 1 &&
          holder->foreign_refs[holder->num_foreign_refs - 1].seen == 0,
          "linear scan did not keep first-match-wins for a duplicate");
    for (int i = 0; i < 8; i++) {
        void* extra = tv_gc_alloc(root->core.gc, 48, TV_OBJ_ARRAY);
        memset((char*)extra + 8, 0, 40);
        tv_foreign_ref_add(holder, extra, root->pid,
                           tv_export_alloc(&root->export_table, extra));
    }
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    CHECK(holder->foreign_ref_index == NULL, "index rebuilt on receive instead of lookup");
    for (int i = 0; i < 5; i++) tv_foreign_ref_mark_seen(holder, (void*)&wrong);
#endif
    CHECK(holder->foreign_ref_index != NULL, "index did not re-engage at 19");
    for (uint32_t i = 0; i < holder->num_foreign_refs; i++)
        holder->foreign_refs[i].seen = 0;
    tv_foreign_ref_mark_seen(holder, objs[0]);
    CHECK(holder->foreign_refs[0].seen == 1 &&
          holder->foreign_refs[10].seen == 0,
          "index did not keep first-match-wins for a duplicate");
    void* after_build = tv_gc_alloc(root->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)after_build + 8, 0, 40);
    tv_foreign_ref_add(holder, after_build, root->pid,
                       tv_export_alloc(&root->export_table, after_build));
    tv_foreign_ref_mark_seen(holder, after_build);
    CHECK(holder->foreign_refs[holder->num_foreign_refs - 1].seen == 1,
          "receive after demand construction was missing from the index");
    tv_foreign_ref_add(holder, NULL, root->pid, 7u);
    CHECK(holder->foreign_ref_index == NULL,
          "a NULL key did not degrade the index to the linear scan");
    holder->result.u64 = 5;
    holder->result_is_ptr = 0;
    holder->result_is_null = 0;
    tv_ps_dispatch(&holder->packed_state);
    handle_completion(holder, 0);
    printf("   ok — grew at 45, rebuilt at 25, dropped at 10, both pins hold\n");

    printf("5. discard-path finalize survives a runtime-less process handle\n");
    tv_proc_wrapper w;
    memset(&w, 0, sizeof w);
    w.header.type = TV_OBJ_PROC_HANDLE;
    atomic_store_explicit(&w.pid_ref_held, 1, memory_order_relaxed);
    tvgc_vm_finalize(NULL, &w);
    CHECK(atomic_load_explicit(&w.pid_ref_held, memory_order_relaxed) == 0,
          "the held flag was not consumed");
    printf("   ok — no crash, flag consumed\n");

    printf("6. a migrated foreign pin follows the pointer to the adopting parent\n");
    {
        tv_process* owner  = tv_process_create(rt, root, 0);
        tv_process* par    = tv_process_create(rt, root, 0);
        tv_process* holder = tv_process_create(rt, par, 0);

        void* obj = tv_gc_alloc(owner->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj != NULL, "owner allocation failed");
        memset((char*)obj + 8, 0, 40);
        uint32_t h = tv_export_alloc(&owner->export_table, obj);
        CHECK(h != 0, "export failed");

        uint32_t owner_pid = owner->pid;
        uint32_t base = atomic_load_explicit(
            &rt->pid_table.entries[owner_pid].refcount, memory_order_acquire);

        tv_foreign_ref_add(holder, obj, owner->pid, h);
        CHECK(atomic_load_explicit(&rt->pid_table.entries[owner->pid].refcount,
                                   memory_order_acquire) == base + 1,
              "the foreign ref did not pin the owner");
        holder->foreign_refs[0].seen = 1;

        tv_pending_adopt_data* pd6 = tv_pg_detach_for_adoption(holder->core.gc);
        tv_foreign_ref_cleanup_on_death(holder, par, rt, pd6);

        uint32_t after = atomic_load_explicit(
            &rt->pid_table.entries[owner->pid].refcount, memory_order_acquire);
        CHECK(after == base + 1,
              "the holder's death dropped the owner's pin (refcount %u, "
              "expected %u)", after, base + 1);

        tv_pg_signal_adoption(holder, par, pd6);
        tv_check_pending_adoption(&par->core);

        CHECK(par->num_foreign_refs == 1,
              "the adopting parent lists %u foreign refs, expected 1 — the pin "
              "did not follow the pointer", par->num_foreign_refs);
        if (par->num_foreign_refs == 1 && after == base + 1) {
            CHECK(par->foreign_refs[0].ptr == obj &&
                  par->foreign_refs[0].owner_pid == owner->pid,
                  "the migrated entry does not name the owner's object");

            tv_process_destroy(rt, NULL, owner);
            CHECK(atomic_load_explicit(
                      &rt->pid_table.entries[owner->pid].pending_destroy_proc,
                      memory_order_acquire) == owner,
                  "the owner was not deferred despite the parent's pin");
            tv_obj_header* oh = (tv_obj_header*)obj;
            CHECK(oh->type == TV_OBJ_ARRAY,
                  "the pinned object is not intact under the parent");

            tv_foreign_ref_cleanup_on_death(par, NULL, rt, NULL);
            CHECK(atomic_load_explicit(
                      &rt->pid_table.entries[owner_pid].refcount,
                      memory_order_acquire) == base - 1,   /* the owner's own pin went with its destroy */
                  "releasing the parent's pin did not restore the count");
        } else {
            tv_process_destroy(rt, NULL, owner);
        }

        tv_process_destroy(rt, NULL, holder);
        tv_process_destroy(rt, NULL, par);
        printf("   ok — the pin crossed, gated the destroy, and released "
               "cleanly\n");
    }

    printf("7. a relayed pin is released, not leaked, when the middle dies\n");
    {
        tv_process* owner2  = tv_process_create(rt, root, 0);
        tv_process* par2    = tv_process_create(rt, root, 0);
        tv_process* mid7    = tv_process_create(rt, par2, 0);
        tv_process* holder2 = tv_process_create(rt, mid7, 0);

        void* obj2 = tv_gc_alloc(owner2->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj2 != NULL, "owner allocation failed");
        memset((char*)obj2 + 8, 0, 40);
        uint32_t h2 = tv_export_alloc(&owner2->export_table, obj2);
        CHECK(h2 != 0, "export failed");

        uint32_t owner2_pid = owner2->pid;
        uint32_t base2 = atomic_load_explicit(
            &rt->pid_table.entries[owner2_pid].refcount, memory_order_acquire);

        tv_foreign_ref_add(holder2, obj2, owner2_pid, h2);
        holder2->foreign_refs[0].seen = 1;

        /* The holder dies toward the middle: the pin rides the package. */
        tv_pending_adopt_data* pd7 = tv_pg_detach_for_adoption(holder2->core.gc);
        tv_foreign_ref_cleanup_on_death(holder2, mid7, rt, pd7);
        tv_pg_signal_adoption(holder2, mid7, pd7);

        /* The middle owns an arena and dies with the package still queued:
           its pre-drain must adopt the pin, and its own death must release
           it — the object is not in the middle's retained closure. */
        void* mine = tv_gc_alloc(mid7->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(mine != NULL, "middle allocation failed");
        memset((char*)mine + 8, 0, 40);
        mid7->result.u64 = 0;
        mid7->result_is_ptr = 0;
        mid7->result_is_null = 0;
        tv_ps_dispatch(&mid7->packed_state);
        handle_completion(mid7, 0);

        uint32_t after7 = atomic_load_explicit(
            &rt->pid_table.entries[owner2_pid].refcount, memory_order_acquire);
        CHECK(after7 == base2,
              "the relayed pin was not released (refcount %u, expected %u) — "
              "the middle's drain dropped the array on the floor",
              after7, base2);

        tv_check_pending_adoption(&par2->core);

        tv_process_destroy(rt, NULL, owner2);
        tv_process_destroy(rt, NULL, holder2);
        /* holder2 died outside a completion, so its parent mid7 (dead with
           one child outstanding) is released here as a completion would */
        tv_process_release_parent(rt, NULL, mid7);
        tv_process_destroy(rt, NULL, par2);
        printf("   ok — the relay adopted the pin and released it cleanly\n");
    }

    static int bare_hook_runs = 0;
    printf("8. a package landing after the holder's last drain goes on to the living ancestor\n");
    {
        /* the sibling-push window: P is DEAD but undestroyed,
           and freight lands after its last completion-time drain */
        tv_process* p8 = tv_process_create(rt, root, 0);
        tv_process* c8 = tv_process_create(rt, p8, 0);
        CHECK(p8 && c8, "processes not created");
        p8->result.u64 = 0;
        p8->result_is_ptr = 0;
        p8->result_is_null = 0;
        tv_ps_dispatch(&p8->packed_state);
        handle_completion(p8, 0);

        tv_process* s8 = tv_process_create(rt, root, 0);
        tv_uobj* u = (tv_uobj*)tv_gc_alloc(s8->core.gc, 48, TV_OBJ_UOBJ);
        CHECK(u != NULL, "uobj allocation failed");
        u->ptr = (uintptr_t)&bare_hook_runs;
        u->dealloc = count_dealloc;
        CHECK(tvgc_register_finalizer(s8->core.gc, u) == 1,
              "finalizer registration failed");
        tv_pending_adopt_data* pd8 = tv_pg_detach_for_adoption(s8->core.gc);
        tv_pg_signal_adoption(s8, p8, pd8);
        s8->result.u64 = 0;
        s8->result_is_ptr = 0;
        s8->result_is_null = 0;
        tv_ps_dispatch(&s8->packed_state);
        handle_completion(s8, 0);

        CHECK(bare_hook_runs == 0, "the freight was reclaimed too early");

        /* The last child's release destroys P; the queue must not strand. */
        c8->result.u64 = 0;
        c8->result_is_ptr = 0;
        c8->result_is_null = 0;
        tv_ps_dispatch(&c8->packed_state);
        handle_completion(c8, 0);

        CHECK(bare_hook_runs == 0, "the freight was destroyed, not handed on (%d)", bare_hook_runs);
        CHECK(atomic_load_explicit(&root->core.adoption_queue,
                                   memory_order_acquire) != NULL,
              "the freight did not reach the living ancestor");
        CHECK(atomic_load_explicit(&rt->orphan_parked,
                                   memory_order_acquire) == NULL,
              "freight with a living ancestor should not be parked");
        tv_check_pending_adoption(&root->core);
        printf("   ok — the queue went on to the root\n");
    }

    static int park_hook_runs = 0;
    printf("9. freight someone may still reference goes on to the living ancestor with its pin\n");
    {
        tv_process* p9 = tv_process_create(rt, root, 0);
        tv_process* c9 = tv_process_create(rt, p9, 0);
        CHECK(p9 && c9, "processes not created");
        p9->result.u64 = 0;
        p9->result_is_ptr = 0;
        p9->result_is_null = 0;
        tv_ps_dispatch(&p9->packed_state);
        handle_completion(p9, 0);

        tv_process* s9 = tv_process_create(rt, root, 0);
        void* obj = tv_gc_alloc(s9->core.gc, 48, TV_OBJ_ARRAY);
        tv_uobj* u9 = (tv_uobj*)tv_gc_alloc(s9->core.gc, 48, TV_OBJ_UOBJ);
        CHECK(obj && u9, "allocation failed");
        memset((char*)obj + 8, 0, 40);
        u9->ptr = (uintptr_t)&park_hook_runs;
        u9->dealloc = count_dealloc;
        CHECK(tvgc_note_immortal(s9->core.gc, obj) == 1, "pin failed");
        CHECK(tvgc_register_finalizer(s9->core.gc, u9) == 1,
              "finalizer registration failed");
        tv_pending_adopt_data* pd9 = tv_pg_detach_for_adoption(s9->core.gc);
        tv_pg_signal_adoption(s9, p9, pd9);
        s9->result.u64 = 0;
        s9->result_is_ptr = 0;
        s9->result_is_null = 0;
        tv_ps_dispatch(&s9->packed_state);
        handle_completion(s9, 0);

        c9->result.u64 = 0;
        c9->result_is_ptr = 0;
        c9->result_is_null = 0;
        tv_ps_dispatch(&c9->packed_state);
        handle_completion(c9, 0);

        CHECK(atomic_load_explicit(&root->core.adoption_queue,
                                   memory_order_acquire) != NULL,
              "immortal-carrying freight did not reach the living ancestor");
        CHECK(park_hook_runs == 0, "handed-on freight was finalized early");
        tvgc_arena* ar9 = (tvgc_arena*)tvgc_arena_of(obj);
        CHECK(atomic_load_explicit(&ar9->magic, memory_order_relaxed)
                  == TVGC_ARENA_MAGIC,
              "the pinned object did not survive the hand-over");
        tv_check_pending_adoption(&root->core);
        printf("   ok — the freight reached the root with its pin readable\n");
    }

    printf("9b. a dead parent and its last child decide one destroy from one count, in either order\n");
    {
        /* The test pins each parent's pid, so a destroy defers its free and the
           destroy-claimed bit stays readable afterwards. */
#ifdef TV_DEBUG_STATS
        uint64_t contested0 = atomic_load_explicit(&rt->stats.destroy_claimed_contested,
                                                   memory_order_relaxed);
#endif

        tv_process* pa = tv_process_create(rt, root, 0);
        tv_process* ca = tv_process_create(rt, pa, 0);
        CHECK(pa && ca, "processes not created");
        uint32_t pa_pid = pa->pid;
        tv_pid_ref_inc(&rt->pid_table, pa_pid);
        pa->result.u64 = 0; pa->result_is_ptr = 0; pa->result_is_null = 0;
        tv_ps_dispatch(&pa->packed_state);
        handle_completion(pa, 0);
        CHECK(!ps_destroy_claimed(tv_ps_load(&pa->packed_state)),
              "parent first: the parent destroyed itself with a child alive");
        ca->result.u64 = 0; ca->result_is_ptr = 0; ca->result_is_null = 0;
        tv_ps_dispatch(&ca->packed_state);
        handle_completion(ca, 0);
        CHECK(ps_destroy_claimed(tv_ps_load(&pa->packed_state)),
              "parent first: the last child's release did not destroy the dead parent");
        tv_pid_ref_dec(rt, pa_pid);

        tv_process* pb = tv_process_create(rt, root, 0);
        tv_process* cb = tv_process_create(rt, pb, 0);
        CHECK(pb && cb, "processes not created");
        uint32_t pb_pid = pb->pid;
        tv_pid_ref_inc(&rt->pid_table, pb_pid);
        cb->result.u64 = 0; cb->result_is_ptr = 0; cb->result_is_null = 0;
        tv_ps_dispatch(&cb->packed_state);
        handle_completion(cb, 0);
        int early = ps_destroy_claimed(tv_ps_load(&pb->packed_state)) != 0;
        CHECK(!early, "child first: the child's release destroyed a parent that is still alive");
        if (!early) {
            pb->result.u64 = 0; pb->result_is_ptr = 0; pb->result_is_null = 0;
            tv_check_pending_adoption(&pb->core);
            tv_ps_dispatch(&pb->packed_state);
            handle_completion(pb, 0);
            CHECK(ps_destroy_claimed(tv_ps_load(&pb->packed_state)),
                  "child first: the childless parent did not destroy itself");
        }
        tv_pid_ref_dec(rt, pb_pid);

#ifdef TV_DEBUG_STATS
        CHECK(atomic_load_explicit(&rt->stats.destroy_claimed_contested,
                                   memory_order_relaxed) == contested0,
              "a second party tried to claim a destroy");
#endif
        printf("   ok — one destroy in each order\n");
    }

    printf("10. a migrated pin survives the adopter's in-flight major\n");
    {
        /* adopted objects arrive black: a pin arriving unseen
           would be swept by the major already running */
        tv_process* owner  = tv_process_create(rt, root, 0);
        tv_process* holder = tv_process_create(rt, root, 0);
        CHECK(owner && holder, "processes not created");

        void* obj = tv_gc_alloc(owner->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(obj != NULL, "owner allocation failed");
        memset((char*)obj + 8, 0, 40);
        uint32_t h10 = tv_export_alloc(&owner->export_table, obj);
        CHECK(h10 != 0, "export failed");
        uint32_t owner_pid = owner->pid;
        uint32_t base10 = atomic_load_explicit(
            &rt->pid_table.entries[owner_pid].refcount, memory_order_acquire);

        tv_foreign_ref_add(holder, obj, owner_pid, h10);
        holder->foreign_refs[0].seen = 1;

        tv_pending_adopt_data* pd10 =
            tv_pg_detach_for_adoption(holder->core.gc);
        tv_foreign_ref_cleanup_on_death(holder, root, rt, pd10);
        CHECK(pd10->migrated_refs_count == 1, "the pin did not migrate");
        tv_pg_signal_adoption(holder, root, pd10);

        tv_gc* rgc = root->core.gc;
        rgc->is_major = 1;
        tvgc_cycle_begin(rgc);
        CHECK(rgc->state == TVGC_STATE_MARK, "major did not start marking");

        tv_check_pending_adoption(&root->core);

        while (!tvgc_mark_done(rgc)) tvgc_mark_step(rgc, 4096);
        tvgc_cycle_to_sweep(rgc);

        uint32_t after10 = atomic_load_explicit(
            &rt->pid_table.entries[owner_pid].refcount, memory_order_acquire);
        CHECK(after10 > base10,
              "the in-flight major swept the freshly adopted pin "
              "(refcount %u, base %u)", after10, base10);

        while (!tvgc_sweep_done(rgc)) tvgc_sweep_step(rgc, 65536);
        tvgc_cycle_end(rgc);

        CHECK(atomic_load_explicit(
                  &rt->pid_table.entries[owner_pid].refcount,
                  memory_order_acquire) > base10,
              "the pin did not outlast the cycle");

        tv_process_destroy(rt, NULL, holder);
        tv_process_destroy(rt, NULL, owner);
        printf("   ok — the pin rode adoption through a running major\n");
    }

    printf("11. a refless flagged death hands its heap over unpruned\n");
    {
        tv_process* owner = tv_process_create(rt, root, 0);
        tv_process* child = tv_process_create(rt, root, 0);
        CHECK(owner && child, "processes not created");

        void* oobj = tv_gc_alloc(owner->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(oobj != NULL, "owner allocation failed");
        memset((char*)oobj + 8, 0, 40);
        uint32_t h11 = tv_export_alloc(&owner->export_table, oobj);
        tv_foreign_ref_add(child, oobj, owner->pid, h11);
        tv_foreign_ref_sweep(child, rt);
        CHECK(child->num_foreign_refs == 0
                  && (child->features & TV_FEAT_HAS_FOREIGN_REFS),
              "the dropped ref should leave the flag with a zero count");

        void* kept = tv_gc_alloc(child->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(kept != NULL, "allocation failed");
        memset((char*)kept + 8, 0, 40);
        CHECK(tv_export_alloc(&child->export_table, kept) != 0,
              "export failed");
        void* garbage = NULL;
        /* Arena-resident garbage (half the huge threshold), 1.4 MB of it. */
        size_t gsz = TVGC_HUGE_THRESHOLD / 2;
        int gn = (int)((170u * 8192u) / gsz);
        for (int i = 0; i < gn; i++) {
            void* g = tv_gc_alloc_nogc(child->core.gc, gsz, TV_OBJ_ARRAY);
            CHECK(g != NULL, "bulk allocation failed");
            memset((char*)g + 8, 0, 64);
            if (!garbage) garbage = g;
        }
        CHECK(child->core.gc->arena_count > TV_PG_SKIP_PRUNE_THRESHOLD,
              "the heap did not cross the prune threshold (%u arenas)",
              child->core.gc->arena_count);

        child->result.u64 = 0;
        child->result_is_ptr = 0;
        child->result_is_null = 0;
        tv_ps_dispatch(&child->packed_state);
        handle_completion(child, 0);

        /* unpruned hand-over: even the garbage crosses whole */
        tvgc_arena* ga = (tvgc_arena*)tvgc_arena_of(garbage);
        CHECK(atomic_load_explicit(&ga->magic, memory_order_relaxed)
                  == TVGC_ARENA_MAGIC
              && tvgc_bm_test(tvgc_arena_block_bm(ga), tvgc_cell_of(garbage)),
              "the refless death still paid the prune");

        tv_check_pending_adoption(&root->core);
        tv_process_destroy(rt, NULL, owner);
        printf("   ok — the count gates the fork; the whole heap crossed\n");
    }

#ifdef TVGC_VERIFY
    printf("12. a refused merge parks the source instead of dropping it\n");
    {
        tv_process* s1 = tv_process_create(rt, root, 0);
        tv_process* s2 = tv_process_create(rt, root, 0);
        CHECK(s1 && s2, "processes not created");
        void* o1 = tv_gc_alloc(s1->core.gc, 48, TV_OBJ_ARRAY);
        void* o2 = tv_gc_alloc(s2->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(o1 && o2, "allocation failed");
        memset((char*)o1 + 8, 0, 40);
        memset((char*)o2 + 8, 0, 40);
        CHECK(tvgc_note_immortal(s2->core.gc, o2) == 1, "pin failed");

        tv_pending_adopt_data* d1 = tv_pg_detach_for_adoption(s1->core.gc);
        tv_pending_adopt_data* d2 = tv_pg_detach_for_adoption(s2->core.gc);

        tv_pending_adopt_data* parked_before = atomic_load_explicit(
            &rt->orphan_parked, memory_order_acquire);
        tvgc_final_fail_pushes = 1;
        tv_pg_merge_adopt_packages(d1, d2, rt);
        tvgc_final_fail_pushes = 0;

        CHECK(atomic_load_explicit(&rt->orphan_parked, memory_order_acquire)
                  != parked_before,
              "the refused merge neither merged nor parked the source");
        tvgc_arena* a2 = (tvgc_arena*)tvgc_arena_of(o2);
        CHECK(atomic_load_explicit(&a2->magic, memory_order_relaxed)
                  == TVGC_ARENA_MAGIC,
              "the parked source's pinned object did not survive");

        tv_pg_destroy_adopt_package(d1, rt);
        s1->result.u64 = 0;
        s1->result_is_ptr = 0;
        s1->result_is_null = 0;
        tv_ps_dispatch(&s1->packed_state);
        handle_completion(s1, 0);
        s2->result.u64 = 0;
        s2->result_is_ptr = 0;
        s2->result_is_null = 0;
        tv_ps_dispatch(&s2->packed_state);
        handle_completion(s2, 0);
        printf("   ok — the source parked whole with its pin readable\n");
    }
#else
    printf("12. merge refusal — skipped, TVGC_VERIFY is off in this build\n");
#endif

    printf("13. a no-value return destroys a private heap on the spot\n");
    {
        tv_process* child = tv_process_create(rt, root, 0);
        CHECK(child != NULL, "process not created");
        void* g = tv_gc_alloc(child->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(g != NULL, "allocation failed");
        memset((char*)g + 8, 0, 40);
        CHECK(child->core.gc->arena_count == 1, "expected one arena, got %u",
              child->core.gc->arena_count);
        tvgc_arena* ga = (tvgc_arena*)tvgc_arena_of(g);

        uint32_t cpid = child->pid;
        tv_pid_ref_inc(&rt->pid_table, cpid);
        child->result.u64 = 0;
        child->result_is_ptr = 0;
        child->result_is_null = 0;
        tv_ps_dispatch(&child->packed_state);
        handle_completion(child, 0);

        CHECK(atomic_load_explicit(&root->core.adoption_queue, memory_order_acquire) == NULL,
              "a no-value return with nothing exported handed its heap to the parent");
        CHECK(child->core.gc->arena_count == 0,
              "the arenas were not destroyed (%u left)", child->core.gc->arena_count);
        CHECK(atomic_load_explicit(&ga->magic, memory_order_relaxed) != TVGC_ARENA_MAGIC,
              "the garbage arena still carries its magic after the destroy");
        tv_pid_ref_dec(rt, cpid);
        printf("   ok — no package, no arena, nothing pruned\n");
    }

    printf("14. a no-value return with a live export hands its heap over whole\n");
    {
        tv_process* child = tv_process_create(rt, root, 0);
        CHECK(child != NULL, "process not created");
        void* kept = tv_gc_alloc(child->core.gc, 48, TV_OBJ_ARRAY);
        void* garbage = tv_gc_alloc(child->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(kept && garbage, "allocation failed");
        memset((char*)kept + 8, 0, 40);
        memset((char*)garbage + 8, 0, 40);
        CHECK(tv_export_alloc(&child->export_table, kept) != 0, "export failed");
        uint32_t arenas = child->core.gc->arena_count;

        child->result.u64 = 0;
        child->result_is_ptr = 0;
        child->result_is_null = 0;
        tv_ps_dispatch(&child->packed_state);
        handle_completion(child, 0);

        tv_pending_adopt_data* pkg = atomic_exchange_explicit(
            &root->core.adoption_queue, NULL, memory_order_acquire);
        CHECK(pkg != NULL, "the exporting no-value return handed nothing over");
        if (pkg) {
            CHECK(pkg->result_ptr == NULL, "a no-value return carried a result pointer");
            CHECK(pkg->adopted_export_tables_count == 1,
                  "the export table did not travel (%u)", pkg->adopted_export_tables_count);
            CHECK(pkg->pkg.arena_count == arenas,
                  "the heap was not handed over whole (%u of %u arenas)",
                  pkg->pkg.arena_count, arenas);
            tvgc_arena* ga = (tvgc_arena*)tvgc_arena_of(garbage);
            CHECK(tvgc_bm_test(tvgc_arena_block_bm(ga), tvgc_cell_of(garbage)),
                  "the small heap was pruned although it has no result to prune for");
            tv_pg_destroy_adopt_package(pkg, rt);
        }
        printf("   ok — whole heap and its table crossed, no result, no prune\n");
    }

    printf("15. a refless valued return grafts whole at any size; one holding a foreign reference prunes above the threshold\n");
    {
        tv_process* small = tv_process_create(rt, root, 0);
        CHECK(small != NULL, "process not created");
        void* res = tv_gc_alloc(small->core.gc, 48, TV_OBJ_ARRAY);
        void* junk = tv_gc_alloc(small->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(res && junk, "allocation failed");
        memset((char*)res + 8, 0, 40);
        memset((char*)junk + 8, 0, 40);
        small->result.ptr = (uintptr_t)res;
        small->result_is_ptr = 1;
        small->result_is_null = 0;
        small->features |= TV_FEAT_RESULT_IS_PTR;
        tv_ps_dispatch(&small->packed_state);
        handle_completion(small, 0);

        tv_pending_adopt_data* pkg = atomic_exchange_explicit(
            &root->core.adoption_queue, NULL, memory_order_acquire);
        CHECK(pkg != NULL, "the valued return handed nothing over");
        if (pkg) {
            CHECK(pkg->result_ptr == res, "the package does not carry the result");
            CHECK(pkg->pkg.arena_count == 1, "expected the one arena, got %u", pkg->pkg.arena_count);
            tvgc_arena* ja = (tvgc_arena*)tvgc_arena_of(junk);
            CHECK(tvgc_bm_test(tvgc_arena_block_bm(ja), tvgc_cell_of(junk)),
                  "a heap under the threshold was pruned");
            tv_pg_destroy_adopt_package(pkg, rt);
        }

        tv_process* big = tv_process_create(rt, root, 0);
        CHECK(big != NULL, "process not created");
        void* bres = tv_gc_alloc(big->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(bres != NULL, "allocation failed");
        memset((char*)bres + 8, 0, 40);
        void* bjunk = NULL;
        size_t gsz = TVGC_HUGE_THRESHOLD / 2;
        int gn = (int)((170u * 8192u) / gsz);
        for (int i = 0; i < gn; i++) {
            void* g = tv_gc_alloc_nogc(big->core.gc, gsz, TV_OBJ_ARRAY);
            CHECK(g != NULL, "bulk allocation failed");
            memset((char*)g + 8, 0, 64);
            if (!bjunk) bjunk = g;
        }
        uint32_t before = big->core.gc->arena_count;
        CHECK(before > TV_PG_SKIP_PRUNE_THRESHOLD,
              "the heap did not cross the prune threshold (%u arenas)", before);
        big->result.ptr = (uintptr_t)bres;
        big->result_is_ptr = 1;
        big->result_is_null = 0;
        big->features |= TV_FEAT_RESULT_IS_PTR;
        tv_ps_dispatch(&big->packed_state);
        handle_completion(big, 0);

        pkg = atomic_exchange_explicit(&root->core.adoption_queue, NULL, memory_order_acquire);
        CHECK(pkg != NULL, "the refless valued return handed nothing over");
        if (pkg) {
            CHECK(pkg->result_ptr == bres, "the package lost its result");
            CHECK(pkg->pkg.arena_count == before,
                  "a refless return was pruned (%u before, %u after)", before, pkg->pkg.arena_count);
            tvgc_arena* ja = (tvgc_arena*)tvgc_arena_of(bjunk);
            CHECK(atomic_load_explicit(&ja->magic, memory_order_relaxed) == TVGC_ARENA_MAGIC
                      && tvgc_bm_test(tvgc_arena_block_bm(ja), tvgc_cell_of(bjunk)),
                  "the refless return's garbage did not cross whole");
            tv_pg_destroy_adopt_package(pkg, rt);
        }

        /* the same heap with one foreign reference takes the pruning row */
        tv_process* held = tv_process_create(rt, root, 0);
        CHECK(held != NULL, "process not created");
        void* rootobj = tv_gc_alloc(root->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(rootobj != NULL, "allocation failed");
        memset((char*)rootobj + 8, 0, 40);
        uint32_t rh = tv_export_alloc(&root->export_table, rootobj);
        tv_foreign_ref_add(held, rootobj, root->pid, rh);
        void* hres = tv_gc_alloc(held->core.gc, 48, TV_OBJ_ARRAY);
        CHECK(hres != NULL, "allocation failed");
        memset((char*)hres + 8, 0, 40);
        void* hjunk = NULL;
        for (int i = 0; i < gn; i++) {
            void* g = tv_gc_alloc_nogc(held->core.gc, gsz, TV_OBJ_ARRAY);
            CHECK(g != NULL, "bulk allocation failed");
            memset((char*)g + 8, 0, 64);
            if (!hjunk) hjunk = g;
        }
        uint32_t hbefore = held->core.gc->arena_count;
        held->result.ptr = (uintptr_t)hres;
        held->result_is_ptr = 1;
        held->result_is_null = 0;
        held->features |= TV_FEAT_RESULT_IS_PTR;
        tv_ps_dispatch(&held->packed_state);
        handle_completion(held, 0);

        pkg = atomic_exchange_explicit(&root->core.adoption_queue, NULL, memory_order_acquire);
        CHECK(pkg != NULL, "the pruned return handed nothing over");
        if (pkg) {
            CHECK(pkg->result_ptr == hres, "the pruned package lost its result");
            CHECK(pkg->pkg.arena_count < hbefore,
                  "pruning returned no arena (%u before, %u after)", hbefore, pkg->pkg.arena_count);
            tvgc_arena* ra = (tvgc_arena*)tvgc_arena_of(hres);
            CHECK(atomic_load_explicit(&ra->magic, memory_order_relaxed) == TVGC_ARENA_MAGIC
                      && tvgc_bm_test(tvgc_arena_block_bm(ra), tvgc_cell_of(hres)),
                  "the result did not survive the prune");
            tvgc_arena* ja = (tvgc_arena*)tvgc_arena_of(hjunk);
            CHECK(atomic_load_explicit(&ja->magic, memory_order_relaxed) != TVGC_ARENA_MAGIC
                      || !tvgc_bm_test(tvgc_arena_block_bm(ja), tvgc_cell_of(hjunk)),
                  "the garbage survived the prune");
            tv_pg_destroy_adopt_package(pkg, rt);
        }
        tv_check_pending_adoption(&root->core);
        printf("   ok — refless heaps cross whole; a held heap above the threshold keeps only its result\n");
    }

    if (tv_guard_on) {
        printf("16. a result branch outlives its handle and foreign sibling\n");
        check_result_branch(rt, root);
        printf("17. a frozen array gives its whole buffer back when it dies\n");
        check_frozen_array_free(rt, root);
    }

    tv_runtime_destroy(rt, 1);
    CHECK(park_hook_runs == 1,
          "teardown reclaim did not run the parked freight's finalizer (%d)",
          park_hook_runs);
    free_program(prog);
    printf("\n%s\n", failures ? "FAILED" : "All adoption-queue checks passed");
    return failures ? 1 : 0;
}
