
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tvapi.h"
#include "../tvgc_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdatomic.h>

#include "tcffi/tvffi_host.h"

/* This test calls the tvapi.h inlines directly instead of loading a plugin,
   so it defines the host pointer itself and supplies the host vtable. */
TVFFI_PLUGIN_HOST_STORAGE
static const tvffi_host_api test_host = {
    TVFFI_HOST_ABI_VERSION, 0,
    tv_gc_alloc_nogc, tv_gc_calloc_nogc,
    tvgc_register_finalizer, tv_io_release_bufring_array,
    tv_io_attach, tv_ffi_fail, tv_ffi_struct_new, tv_gc_write_barrier_ptr_fn,
};

extern void* tv_asm_coro_alloc(tv_gc* gc, tv_loaded_program* prog,
                               uint32_t* const_base, uint16_t d);

static void build_function(tv_loaded_function* fn,
                           const uint32_t* code, uint32_t code_count,
                           uint8_t max_reg) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = code_count;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = max_reg;
    fn->memory = calloc(code_count, sizeof(uint32_t));
    assert(fn->memory);
    memcpy(fn->memory, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory;
}

typedef struct test_env {
    tv_loaded_program* prog;
    tv_runtime         rt;
    tv_scheduler       sched;
} test_env;

static void test_env_init(test_env* env) {
    env->prog = calloc(1, sizeof(tv_loaded_program));
    assert(env->prog);
    env->prog->version = TVBC_VERSION;
    env->prog->num_functions = 1;
    env->prog->functions = calloc(1, sizeof(tv_loaded_function));
    assert(env->prog->functions);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&env->prog->functions[0], code, 2, 1);
    env->prog->entry_func_index = 0;
    tv_runtime_init(&env->rt, env->prog, 256);
    memset(&env->sched, 0, sizeof(env->sched));
    env->sched.runtime = (struct tv_runtime*)&env->rt;
    tv_mutex_init(&env->sched.global_mutex);
    env->rt.scheduler = env->sched;
    tv_mutex_init(&env->rt.scheduler.global_mutex);   /* the copy gets its own lock, never a copied one */
}

static void test_env_destroy(test_env* env) {
    tv_mutex_destroy(&env->rt.scheduler.global_mutex);
    tv_mutex_destroy(&env->sched.global_mutex);
    tv_runtime_shutdown(&env->rt);
    free(env->prog->functions[0].memory);
    free(env->prog->functions);
    free(env->prog);
}

static _Atomic int dealloc_count = 0;

static void counting_dealloc(void* p) {
    atomic_fetch_add_explicit(&dealloc_count, 1, memory_order_relaxed);
    free(p);
}

static int test_uobj_cycle_and_coroutine(void) {
    printf("\n=== Families Test 1: a cycle finalizes uobjs and coroutines ===\n");

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;
    int failed = 0;

    atomic_store_explicit(&dealloc_count, 0, memory_order_relaxed);
    uint32_t fin_before = core->gc->fin_count;

    for (int i = 0; i < 3; i++) {
        tv_uobj* u = tvffi_uobj_new(core, (uintptr_t)malloc(32),
                                    counting_dealloc);
        if (!u) { printf("  FAILED: uobj %d not created\n", i); failed = 1; }
    }
    if (!failed && core->gc->fin_count != fin_before + 3) {
        printf("  FAILED: %u registered, want %u\n",
               core->gc->fin_count, fin_before + 3);
        failed = 1;
    }

    uint32_t consts[2] = { 0, 0 };
    void* coro = tv_asm_coro_alloc(core->gc, env.prog, &consts[1], 1);
    if (!coro) { printf("  FAILED: coroutine not created\n"); failed = 1; }
    if (!failed && core->gc->fin_count != fin_before + 4) {
        printf("  FAILED: the coroutine did not register (%u entries)\n",
               core->gc->fin_count);
        failed = 1;
    }

    /* nothing roots any of them: the cycle must finalize all four */
    core->gc->is_major = 1;
    tv_gc_collect(core->gc, core);

    int count = atomic_load_explicit(&dealloc_count, memory_order_relaxed);
    if (!failed && count != 3) {
        printf("  FAILED: %d native payloads freed, want 3\n", count);
        failed = 1;
    }
    if (!failed && core->gc->fin_count != fin_before) {
        printf("  FAILED: %u entries survive the cycle, want %u\n",
               core->gc->fin_count, fin_before);
        failed = 1;
    }

    tv_process_destroy(&env.rt, NULL, proc);
    test_env_destroy(&env);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_teardown_without_cycle(void) {
    printf("\n=== Families Test 2: teardown reclaims without a cycle ===\n");

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;
    int failed = 0;

    atomic_store_explicit(&dealloc_count, 0, memory_order_relaxed);

    for (int i = 0; i < 2; i++) {
        tv_uobj* u = tvffi_uobj_new(core, (uintptr_t)malloc(16),
                                    counting_dealloc);
        if (!u) { printf("  FAILED: uobj %d not created\n", i); failed = 1; }
    }
    uint32_t consts[2] = { 0, 0 };
    void* coro = tv_asm_coro_alloc(core->gc, env.prog, &consts[1], 1);
    if (!coro) { printf("  FAILED: coroutine not created\n"); failed = 1; }

    /* no collect: the destroy path's walk is the only reclaimer */
    tv_process_destroy(&env.rt, NULL, proc);

    int count = atomic_load_explicit(&dealloc_count, memory_order_relaxed);
    if (!failed && count != 2) {
        printf("  FAILED: %d native payloads freed at destroy, want 2\n", count);
        failed = 1;
    }

    test_env_destroy(&env);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_array_ctor_over_dirty_cell(void) {
    printf("\n=== Families Test 3: a fresh array is safe over a recycled cell ===\n");

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;
    int failed = 0;

    /* dirty a batch of same-sized cells, then let them go: no finalizer is
       registered for these, so the sweep just reclaims the storage */
    for (int i = 0; i < 64; i++) {
        void* dirty = tv_gc_alloc(core->gc, sizeof(tv_array), TV_OBJ_ARRAY);
        if (!dirty) break;
        memset((char*)dirty + sizeof(tv_obj_header), 0xAB,
               sizeof(tv_array) - sizeof(tv_obj_header));
    }
    core->gc->is_major = 1;
    tv_gc_collect(core->gc, core);

    uintptr_t addr = tv_array_alloc(core, 0);
    tv_array* arr = (tv_array*)addr;
    if (!arr) {
        printf("  FAILED: the constructor returned nothing\n");
        failed = 1;
    }
    if (!failed && arr->data != NULL) {
        printf("  FAILED: data is %p, want null — the finalizer would free it\n",
               (void*)arr->data);
        failed = 1;
    }
    if (!failed && (arr->len != 0 || arr->cap != 0 || arr->esize != 0)) {
        printf("  FAILED: len=%llu cap=%llu esize=%u, want zeroes\n",
               (unsigned long long)arr->len, (unsigned long long)arr->cap,
               (unsigned)arr->esize);
        failed = 1;
    }
    if (!failed && arr->isptr != 0) {
        printf("  FAILED: isptr=%u, want the requested 0\n", (unsigned)arr->isptr);
        failed = 1;
    }

    /* the array is unrooted and half-built: a collection here must survive it */
    core->gc->is_major = 1;
    tv_gc_collect(core->gc, core);

    tv_process_destroy(&env.rt, NULL, proc);
    test_env_destroy(&env);

    if (!failed) printf("  PASSED\n");
    return failed;
}

extern void tvgc_vm_finalize(tv_gc* gc, void* obj);

static int test_bufring_arm_releases_bitmap(void) {
    printf("\n=== Families Test 4: the ring arm releases the null bitmap ===\n");
    int failed = 0;

    /* the ring flag is only set on Linux, so set it by hand and drive the arm
       with no collector, which is the shape a discarded package finalizes in */
    tv_array a;
    memset(&a, 0, sizeof a);
    a.header.type = TV_OBJ_ARRAY;
    a.ext_flags = TV_ARRAY_EXT_BUFRING;
    a.data = (uint8_t*)&a;   /* the ring owns the payload; the arm must still clear this */
    a.nullbm = (uint8_t*)TV_CALLOC(1, 8);
    if (!a.nullbm) { printf("  FAILED: no bitmap to release\n"); return 1; }

    tvgc_vm_finalize(NULL, &a);

    if (a.nullbm != NULL) {
        printf("  FAILED: the ring arm returned before releasing the bitmap\n");
        TV_FREE(a.nullbm);
        failed = 1;
    }
    if (!failed && a.data != NULL) {
        printf("  FAILED: the ring arm left the data pointer set\n");
        failed = 1;
    }

    if (!failed) printf("  PASSED\n");
    return failed;
}

int main(void) {
    tvffi_host = &test_host;

    printf("=== Type-V finalize families ===\n");

    int failures = 0;
    failures += test_uobj_cycle_and_coroutine();
    failures += test_teardown_without_cycle();
    failures += test_array_ctor_over_dirty_cell();
    failures += test_bufring_arm_releases_bitmap();

    printf("\n=== Finalize families: %s (%d failures) ===\n",
           failures ? "SOME FAILED" : "ALL PASSED", failures);
    return failures;
}