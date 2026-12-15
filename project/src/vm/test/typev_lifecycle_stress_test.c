
#include "tv_time.h"
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_kill.h"
#include "../tvgc.h"
#include "../tvgc_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_thread.h"
#include <time.h>


static void build_function(tv_loaded_function* fn,
                           const uint32_t* const_pool, uint16_t const_count,
                           const uint32_t* code, uint32_t code_count,
                           uint8_t num_params, uint8_t max_reg) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = const_count;
    fn->code_size = code_count;
    fn->num_params = num_params;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = max_reg;

    uint32_t total = const_count + code_count;
    fn->memory = calloc(total, sizeof(uint32_t));
    assert(fn->memory);
    if (const_pool && const_count > 0)
        memcpy(fn->memory, const_pool, const_count * sizeof(uint32_t));
    memcpy(fn->memory + const_count, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory + const_count;
}

static tv_loaded_program* create_program(uint16_t num_functions,
                                          uint16_t entry_func,
                                          uint16_t num_globals) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->flags = 0;
    prog->num_functions = num_functions;
    prog->functions = calloc(num_functions, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = entry_func;
    prog->num_globals = num_globals;
    prog->n_ptr_globals = 0;
    prog->num_structs = 0;
    prog->num_classes = 0;
    prog->num_strings = 1;
    prog->strings = calloc(1, sizeof(tv_loaded_string));
    prog->strings[0].length = 4;
    prog->strings[0].data = (char*)"test";
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++)
        free(prog->functions[i].memory);
    free(prog->functions);
    free(prog->strings);
    free(prog);
}

static uint64_t now_ns(void) {
    return tv_now_ns();
}


#define WAVE_SIZE  1000
#define NUM_WAVES  10
#define TOTAL_PROCS (WAVE_SIZE * NUM_WAVES)

static int test_sustained_10k_lifecycle(void) {
    printf("\n=== Test 1: Sustained 10K+ process lifecycle [%d waves x %d] ===\n",
           NUM_WAVES, WAVE_SIZE);

    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    tv_runtime rt;
    tv_runtime_init(&rt, prog, 16384);

    uint64_t t0 = now_ns();
    int failures = 0;

    for (int wave = 0; wave < NUM_WAVES; wave++) {
        tv_process* procs[WAVE_SIZE];

        for (int i = 0; i < WAVE_SIZE; i++) {
            procs[i] = tv_process_create(&rt, NULL, 0);
            if (!procs[i]) {
                fprintf(stderr, "  FAIL: wave %d, proc %d: create returned NULL\n",
                        wave, i);
                failures++;
                for (int j = i + 1; j < WAVE_SIZE; j++) procs[j] = NULL;
                break;
            }
            tv_packed_state_t ps = tv_ps_load(&procs[i]->packed_state);
            while (1) {
                tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
                if (tv_ps_cas(&procs[i]->packed_state, &ps, d)) break;
            }
        }

        for (int i = 0; i < WAVE_SIZE; i += 2) {
            if (procs[i]) {
                tv_proc_kill(procs[i], 1, &rt);
                procs[i]->exit_status = 1;
                tv_packed_state_t ps = tv_ps_load(&procs[i]->packed_state);
                while (1) {
                    tv_packed_state_t d = ps_set_state(ps, TV_PROC_DEAD);
                    if (tv_ps_cas(&procs[i]->packed_state, &ps, d)) break;
                }
            }
        }

        for (int i = 0; i < WAVE_SIZE; i++) {
            if (procs[i])
                tv_process_destroy(&rt, NULL, procs[i]);
        }
    }

    uint64_t elapsed = now_ns() - t0;
    double ms = (double)elapsed / 1e6;
    double procs_per_sec = (double)TOTAL_PROCS / ((double)elapsed / 1e9);

    printf("  %d processes, %.1fms (%.0f proc/s)\n", TOTAL_PROCS, ms, procs_per_sec);

    if (failures) {
        printf("  FAILED (%d failures)\n", failures);
    } else {
        printf("  PASSED\n");
    }

    tv_runtime_shutdown(&rt);
    free_program(prog);
    return failures > 0 ? 1 : 0;
}


#define GC_STRESS_PROCS  100
#define GC_STRESS_ALLOCS 50
#define GC_STRESS_CYCLES 5
#define CANARY_BYTE      0xAB

static int test_gc_lifecycle_smoke(void) {
    printf("\n=== Test 2: GC lifecycle smoke [%d procs x %d allocs x %d GC] ===\n",
           GC_STRESS_PROCS, GC_STRESS_ALLOCS, GC_STRESS_CYCLES);

    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    tv_runtime rt;
    tv_runtime_init(&rt, prog, 4096);

    int failures = 0;
    uint64_t t0 = now_ns();

    tv_process* procs[GC_STRESS_PROCS];
    void* roots[GC_STRESS_PROCS];
    memset(roots, 0, sizeof(roots));

    for (int i = 0; i < GC_STRESS_PROCS; i++) {
        procs[i] = tv_process_create(&rt, NULL, 0);
        assert(procs[i]);
        tv_packed_state_t ps = tv_ps_load(&procs[i]->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&procs[i]->packed_state, &ps, d)) break;
        }
    }

    for (int cycle = 0; cycle < GC_STRESS_CYCLES; cycle++) {
        for (int i = 0; i < GC_STRESS_PROCS; i++) {
            tv_gc* gc = procs[i]->core.gc;
            size_t payload = 32 - sizeof(tv_obj_header);

            for (int a = 0; a < GC_STRESS_ALLOCS; a++) {
                tv_array* obj = (tv_array*)tv_gc_alloc(
                    gc, sizeof(tv_array) + payload, TV_OBJ_ARRAY);
                if (!obj) {
                    fprintf(stderr, "  FAIL: proc %d, cycle %d, alloc %d: OOM\n",
                            i, cycle, a);
                    failures++;
                    goto gc_cleanup;
                }
                obj->len = payload;
                obj->cap = payload;
                obj->isptr = 0;
                obj->esize = 1;
                obj->ext_flags = 0;
                obj->_pad_ext = 0;
                obj->bufring_buf_id = 0;
                obj->bufring_worker = 0;
                obj->data = (uint8_t*)(obj + 1);
                obj->nullbm = NULL;
                memset(obj->data, CANARY_BYTE, payload);
                procs[i]->core.base[0].ptr = (uintptr_t)obj;
                roots[i] = obj;
            }

            tv_gc_collect(gc, &procs[i]->core);

            if (roots[i]) {
                uint8_t* data = (uint8_t*)roots[i] + sizeof(tv_array);
                for (size_t b = 0; b < payload; b++) {
                    if (data[b] != CANARY_BYTE) {
                        fprintf(stderr, "  FAIL: proc %d, cycle %d: canary corrupted at byte %zu (0x%02x != 0x%02x)\n",
                                i, cycle, b, data[b], CANARY_BYTE);
                        failures++;
                        goto gc_cleanup;
                    }
                }
            }
        }
    }

    for (int i = 0; i < GC_STRESS_PROCS; i++) {
        uint8_t st = ps_state(tv_ps_load(&procs[i]->packed_state));
        if (st != TV_PROC_RUNNING) {
            fprintf(stderr, "  FAIL: proc %d state=%u (expected RUNNING)\n", i, st);
            failures++;
        }
    }

gc_cleanup:
    for (int i = 0; i < GC_STRESS_PROCS; i++) {
        if (procs[i])
            tv_process_destroy(&rt, NULL, procs[i]);
    }

    uint64_t elapsed = now_ns() - t0;
    printf("  %.1fms, %d total GC cycles\n",
           (double)elapsed / 1e6, GC_STRESS_PROCS * GC_STRESS_CYCLES);

    if (failures) {
        printf("  FAILED (%d failures)\n", failures);
    } else {
        printf("  PASSED\n");
    }

    tv_runtime_shutdown(&rt);
    free_program(prog);
    return failures > 0 ? 1 : 0;
}


static int test_recycled_result_is_null(void) {
    printf("\n=== Test 3: a recycled process starts non-null ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    tv_runtime rt;
    tv_runtime_init(&rt, prog, 4096);

    int failures = 0;

    tv_worker cache_home;
    memset(&cache_home, 0, sizeof cache_home);

    /* A first life that returned null leaves exactly this byte behind;
       destroy with a worker sends the struct into that worker's cache. */
    tv_process* p1 = tv_process_create(&rt, NULL, 0);
    assert(p1);
    p1->result_is_null = 1;
    p1->inline_seq = 7;          /* a drain sequence from the first life */
    tv_ps_claim_destroy(&p1->packed_state);
    tv_process_destroy(&rt, &cache_home, p1);

    /* The next create on the same worker must hand back the same struct,
       and it must not carry the previous life's null flag. */
    tv_process* p_root = tv_process_create(&rt, NULL, 0);
    assert(p_root);
    p_root->core.current_worker = (struct tv_worker*)&cache_home;
    tv_process* p2 = tv_process_create(&rt, p_root, 0);
    assert(p2);

    if (p2 != p1) {
        printf("  FAIL: the cache did not hand back the recycled struct (%p vs %p)\n",
               (void*)p2, (void*)p1);
        failures++;
    } else if (p2->result_is_null != 0) {
        printf("  FAIL: recycled process reports result_is_null=%u before any return\n",
               p2->result_is_null);
        failures++;
    } else if (p2->inline_seq != 0) {
        printf("  FAIL: recycled process carries inline_seq=%u; its first wake would skip the inline run\n",
               p2->inline_seq);
        failures++;
    } else {
        printf("  PASSED\n");
    }

    tv_process_destroy(&rt, NULL, p2);
    tv_process_destroy(&rt, NULL, p_root);

    tv_runtime_shutdown(&rt);
    free_program(prog);
    return failures > 0 ? 1 : 0;
}


static int test_create_pin_refusal(void) {
#ifndef TVGC_VERIFY
    printf("\n=== Test 4: refused globals pin — skipped, TVGC_VERIFY off ===\n");
    return 0;
#else
    printf("\n=== Test 4: a refused globals pin fails the create cleanly ===\n");

    tv_loaded_program* prog = create_program(1, 0, 1);
    prog->n_ptr_globals = 1;
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    tv_runtime rt;
    tv_runtime_init(&rt, prog, 4096);

    int failures = 0;

    tv_process* p_root = tv_process_create(&rt, NULL, 0);
    assert(p_root);
    void* g = tv_gc_alloc(p_root->core.gc, sizeof(tv_struct), TV_OBJ_STRUCT);
    assert(g);
    p_root->core.G[0] = (uint64_t)(uintptr_t)g;

    tvgc_final_fail_pushes = 1;
    tv_process* p2 = tv_process_create(&rt, p_root, 0);
    tvgc_final_fail_pushes = 0;

    if (p2 != NULL) {
        printf("  FAIL: a refused pin still produced a process\n");
        failures++;
        tv_process_destroy(&rt, NULL, p2);
    } else if (rt.shared_G != NULL) {
        printf("  FAIL: the failed create published the globals anyway\n");
        failures++;
    } else {
        tv_process* p3 = tv_process_create(&rt, p_root, 0);
        if (!p3) {
            printf("  FAIL: the clean retry failed\n");
            failures++;
        } else {
            if (rt.shared_G == NULL) {
                printf("  FAIL: the retry did not publish the globals\n");
                failures++;
            }
            tv_process_destroy(&rt, NULL, p3);
        }
    }
    if (!failures) printf("  PASSED\n");

    tv_process_destroy(&rt, NULL, p_root);
    tv_runtime_shutdown(&rt);
    free_program(prog);
    return failures > 0 ? 1 : 0;
#endif
}

int main(void) {
    printf("=== Type-V Lifecycle Stress Tests ===\n");

    int failures = 0;
    failures += test_sustained_10k_lifecycle();
    failures += test_gc_lifecycle_smoke();
    failures += test_recycled_result_is_null();
    failures += test_create_pin_refusal();

    printf("\n=== Lifecycle Stress Tests: %s ===\n",
           failures ? "SOME FAILED" : "ALL PASSED");
    return failures;
}
