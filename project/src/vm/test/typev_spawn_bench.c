
#include "tv_time.h"
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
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
    prog->num_strings = 0;
    prog->strings = NULL;
    prog->num_globals = num_globals;
    if (num_globals > 0) {
        prog->globals = calloc(num_globals, sizeof(tv_loaded_global));
        assert(prog->globals);
    }
    prog->num_structs = 0;
    prog->struct_shapes = NULL;
    prog->num_classes = 0;
    prog->class_shapes = NULL;
    prog->num_functions = num_functions;
    prog->functions = calloc(num_functions, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = entry_func;
    prog->num_method_slots = 0;
    prog->num_method_names = 0;
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++)
        free(prog->functions[i].memory);
    free(prog->functions);
    free(prog->globals);
    free(prog->strings);
    free(prog);
}

static uint64_t run_and_get_result(tv_loaded_program* prog,
                                    uint32_t num_workers,
                                    uint8_t* exit_status) {
    tv_runtime* rt = tv_runtime_create(prog, num_workers, 4, 4096);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}

static double now_ms(void) {
    return (double)tv_now_ns() / 1e6;
}


static int bench_recycle_storm(void) {
    printf("\n=== Bench 1: Recycle storm (10K spawn+await+release) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 10000),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 6, 1),

            make_aj(FORII, 0, 8),

            make_ad(PROC_SPAWN, 4, 1),
            make_abc(PROC_SET_ARG, 4, 6, 0),
            make_ad(PROC_START, 4, 0),
            make_abc(PROC_AWAIT, 5, 4, 9),
            make_abc(PROC_GET_RET, 5, 4, 0),
            make_abc(ADD_IU_RR, 3, 3, 5),

            make_aj(FORLI, 0, -8),

            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 9);
    }

    double t0 = now_ms();
    uint8_t exit_st;
    uint64_t result = run_and_get_result(prog, 4, &exit_st);
    double elapsed = now_ms() - t0;

    printf("  result=%llu (expected 10000), exit=%u, time=%.1fms\n",
           (unsigned long long)result, exit_st, elapsed);

    free_program(prog);

    if (result != 10000 || exit_st != 0) {
        printf("  FAILED\n");
        return 1;
    }
    printf("  PASSED (%.1fms, %.2fus/spawn)\n", elapsed, elapsed * 1000.0 / 10000);
    return 0;
}


static int bench_channel_pingpong(void) {
    printf("\n=== Bench 2: Channel ping-pong (10K spawn+chan+await) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 3);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 10000),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 15, 7),

            make_aj(FORII, 0, 12),

            make_ad(MOV_RI, 20, 0),
            make_abc(CHAN_NEW, 10, 20, 0),
            make_ad(PROC_SPAWN, 11, 1),
            make_abc(PROC_SET_ARG_CHAN, 11, 10, 0),
            make_abc(PROC_SET_ARG, 11, 15, 1),
            make_ad(PROC_START, 11, 0),
            make_abc(CHAN_RECV, 12, 10, 13),
            make_abc(ADD_IU_RR, 3, 3, 12),
            make_abc(PROC_AWAIT, 14, 11, 14),
            make_ad(CHAN_CLOSE, 10, 0),

            make_aj(FORLI, 0, -12),

            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 20);
    }

    double t0 = now_ms();
    uint8_t exit_st;
    uint64_t result = run_and_get_result(prog, 4, &exit_st);
    double elapsed = now_ms() - t0;

    uint64_t expected = 10000ULL * 7;
    printf("  result=%llu (expected %llu), exit=%u, time=%.1fms\n",
           (unsigned long long)result, (unsigned long long)expected,
           exit_st, elapsed);

    free_program(prog);

    if (result != expected || exit_st != 0) {
        printf("  FAILED\n");
        return 1;
    }
    printf("  PASSED (%.1fms, %.2fus/op)\n", elapsed, elapsed * 1000.0 / 10000);
    return 0;
}


static int bench_fanout(void) {
    printf("\n=== Bench 3: Fan-out (10K concurrent spawns) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_SEND, 1, 2, 0),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 3);
    }

    {
        uint32_t consts[] = { 0, 10000, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 15, 1),
            make_ad(MOV_RI, 16, 10000),
            make_abc(CHAN_NEW, 10, 16, 0),

            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 10000),
            make_ad(MOV_RI, 2, 1),

            make_aj(FORII, 0, 5),

            make_ad(PROC_SPAWN, 11, 1),
            make_abc(PROC_SET_ARG, 11, 15, 0),
            make_abc(PROC_SET_ARG_CHAN, 11, 10, 1),
            make_ad(PROC_START, 11, 0),

            make_aj(FORLI, 0, -5),

            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 3, 0),

            make_aj(FORII, 0, 3),

            make_abc(CHAN_RECV, 20, 10, 21),
            make_abc(ADD_IU_RR, 3, 3, 20),

            make_aj(FORLI, 0, -3),

            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 3,
                       code, sizeof(code)/sizeof(code[0]), 0, 21);
    }

    double t0 = now_ms();
    uint8_t exit_st;
    uint64_t result = run_and_get_result(prog, 4, &exit_st);
    double elapsed = now_ms() - t0;

    printf("  result=%llu (expected 10000), exit=%u, time=%.1fms\n",
           (unsigned long long)result, exit_st, elapsed);

    free_program(prog);

    if (result != 10000 || exit_st != 0) {
        printf("  FAILED\n");
        return 1;
    }
    printf("  PASSED (%.1fms, %.2fus/spawn)\n", elapsed, elapsed * 1000.0 / 10000);
    return 0;
}


int main(void) {
    printf("============================================\n");
    printf("  Micro-process throughput benchmark (T06)\n");
    printf("============================================\n");

    int failed = 0;
    failed += bench_recycle_storm();
    failed += bench_channel_pingpong();
    failed += bench_fanout();

    printf("\n============================================\n");
    if (failed) {
        printf("  %d benchmark(s) FAILED\n", failed);
    } else {
        printf("  All benchmarks PASSED\n");
    }
    printf("============================================\n");

    return failed ? 1 : 0;
}
