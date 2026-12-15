
#include "tv_time.h"
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <time.h>

extern void tv_channel_debug_dump_counters(void);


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
                                          uint16_t entry_func) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->flags = 0;
    prog->num_strings = 0;
    prog->strings = NULL;
    prog->num_globals = 0;
    prog->globals = NULL;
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
    free(prog);
}

static double now_ms(void) {
    return (double)tv_now_ns() / 1e6;
}

static void print_json(const char* bench, uint32_t workers,
                       double elapsed_ms, uint64_t result,
                       uint8_t exit_status, uint64_t expected) {
    printf("{\"bench\":\"%s\",\"workers\":%u,\"elapsed_ms\":%.3f,"
           "\"result\":%llu,\"expected\":%llu,\"exit_status\":%u,"
           "\"pass\":%s}\n",
           bench, workers, elapsed_ms,
           (unsigned long long)result, (unsigned long long)expected,
           exit_status,
           (result == expected && exit_status == 0) ? "true" : "false");
    fflush(stdout);
}


static void build_loop_sender(tv_loaded_function* fn) {
    uint32_t code[] = {
        make_ad(MOV_RI, 2, 0),
        make_abc(MOV_RR, 3, 1, 0),
        make_ad(MOV_RI, 4, 1),
        make_ad(MOV_RI, 5, 1),
        make_aj(FORII, 2, 2),
        make_abc(CHAN_SEND, 0, 6, 5),
        make_aj(FORLI, 2, -2),
        make_ad(MOV_RI, 7, 0),
        make_ad(FS_RET, 7, 1),
    };
    build_function(fn, NULL, 0, code, sizeof(code)/sizeof(code[0]), 2, 7);
}


static int bench_pingpong(uint32_t workers) {
    tv_loaded_program* prog = create_program(2, 1);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 4, 0),
            make_abc(MOV_RR, 5, 2, 0),
            make_ad(MOV_RI, 6, 1),
            make_aj(FORII, 4, 3),
            make_abc(CHAN_RECV, 7, 0, 8),
            make_abc(CHAN_SEND, 1, 9, 7),
            make_aj(FORLI, 4, -3),
            make_ad(MOV_RI, 10, 0),
            make_ad(FS_RET, 10, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 3, 10);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 15, 500),
            make_ad(MOV_RI, 16, 1000),
            make_abc(MUL_IU_RR, 14, 15, 16),
            make_ad(MOV_RI, 13, 1),
            make_abc(CHAN_NEW, 10, 13, 0),
            make_abc(CHAN_NEW, 11, 13, 0),
            make_ad(PROC_SPAWN, 12, 1),
            make_abc(PROC_SET_ARG_CHAN, 12, 10, 0),
            make_abc(PROC_SET_ARG_CHAN, 12, 11, 1),
            make_abc(PROC_SET_ARG, 12, 14, 2),
            make_ad(PROC_START, 12, 0),
            make_ad(MOV_RI, 0, 0),
            make_abc(MOV_RR, 1, 14, 0),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 17, 1),
            make_aj(FORII, 0, 4),
            make_abc(CHAN_SEND, 10, 20, 17),
            make_abc(CHAN_RECV, 18, 11, 19),
            make_abc(ADD_IU_RR, 3, 3, 18),
            make_aj(FORLI, 0, -4),
            make_abc(PROC_AWAIT, 21, 12, 22),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(CHAN_CLOSE, 11, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 22);
    }

    uint64_t expected = 500000ULL;
    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    tv_channel_debug_dump_counters();
    print_json("pingpong", workers, elapsed, result, exit_st, expected);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


static int bench_many_to_one(uint32_t workers) {
    tv_loaded_program* prog = create_program(2, 1);

    build_loop_sender(&prog->functions[0]);

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 15, 500),
            make_ad(MOV_RI, 16, 1000),
            make_abc(MUL_IU_RR, 14, 15, 16),
            make_ad(MOV_RI, 60, 1024),
            make_abc(CHAN_NEW, 10, 60, 0),
            make_ad(MOV_RI, 40, 0),
            make_ad(MOV_RI, 41, 10),
            make_ad(MOV_RI, 42, 1),
            make_aj(FORII, 40, 5),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 10, 0),
            make_abc(PROC_SET_ARG, 50, 14, 1),
            make_ad(PROC_START, 50, 0),
            make_aj(FORLI, 40, -5),
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 15, 5000),
            make_ad(MOV_RI, 16, 1000),
            make_abc(MUL_IU_RR, 1, 15, 16),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_aj(FORII, 0, 3),
            make_abc(CHAN_RECV, 20, 10, 21),
            make_abc(ADD_IU_RR, 3, 3, 20),
            make_aj(FORLI, 0, -3),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 60);
    }

    uint64_t expected = 5000000ULL;
    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    tv_channel_debug_dump_counters();
    print_json("many_to_one", workers, elapsed, result, exit_st, expected);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


static int bench_selective_recv(uint32_t workers) {
    tv_loaded_program* prog = create_program(2, 1);

    build_loop_sender(&prog->functions[0]);

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 15, 250),
            make_ad(MOV_RI, 16, 1000),
            make_abc(MUL_IU_RR, 14, 15, 16),
            make_ad(MOV_RI, 60, 512),
            make_abc(CHAN_NEW, 10, 60, 0),
            make_abc(CHAN_NEW, 11, 60, 0),
            make_abc(CHAN_NEW, 12, 60, 0),
            make_abc(CHAN_NEW, 13, 60, 0),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 10, 0),
            make_abc(PROC_SET_ARG, 50, 14, 1),
            make_ad(PROC_START, 50, 0),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 11, 0),
            make_abc(PROC_SET_ARG, 50, 14, 1),
            make_ad(PROC_START, 50, 0),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 12, 0),
            make_abc(PROC_SET_ARG, 50, 14, 1),
            make_ad(PROC_START, 50, 0),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 13, 0),
            make_abc(PROC_SET_ARG, 50, 14, 1),
            make_ad(PROC_START, 50, 0),
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 15, 1000),
            make_ad(MOV_RI, 16, 1000),
            make_abc(MUL_IU_RR, 1, 15, 16),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 39, 1),
            make_aj(FORII, 0, 8),
            make_ad(SELECT_BEGIN, 30, 4),
            make_abc(SELECT_ADD_RECV, 30, 10, 35),
            make_abc(SELECT_ADD_RECV, 30, 11, 36),
            make_abc(SELECT_ADD_RECV, 30, 12, 37),
            make_abc(SELECT_ADD_RECV, 30, 13, 38),
            make_ad(SELECT_WAIT, 30, 0),
            make_abc(ADD_IU_RR, 3, 3, 39),
            make_aj(FORLI, 0, -8),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(CHAN_CLOSE, 11, 0),
            make_ad(CHAN_CLOSE, 12, 0),
            make_ad(CHAN_CLOSE, 13, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 60);
    }

    uint64_t expected = 1000000ULL;
    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    tv_channel_debug_dump_counters();
    print_json("selective_recv", workers, elapsed, result, exit_st, expected);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


static int bench_gc_pressure(uint32_t workers) {
    tv_loaded_program* prog = create_program(2, 1);

    build_loop_sender(&prog->functions[0]);

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 15, 100),
            make_ad(MOV_RI, 16, 1000),
            make_abc(MUL_IU_RR, 14, 15, 16),
            make_ad(MOV_RI, 60, 128),
            make_abc(CHAN_NEW, 10, 60, 0),
            make_ad(MOV_RI, 40, 0),
            make_ad(MOV_RI, 41, 25),
            make_ad(MOV_RI, 42, 1),
            make_aj(FORII, 40, 5),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 10, 0),
            make_abc(PROC_SET_ARG, 50, 14, 1),
            make_ad(PROC_START, 50, 0),
            make_aj(FORLI, 40, -5),
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 15, 2500),
            make_ad(MOV_RI, 16, 1000),
            make_abc(MUL_IU_RR, 1, 15, 16),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_aj(FORII, 0, 3),
            make_abc(CHAN_RECV, 20, 10, 21),
            make_abc(ADD_IU_RR, 3, 3, 20),
            make_aj(FORLI, 0, -3),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 60);
    }

    uint64_t expected = 2500000ULL;
    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    tv_channel_debug_dump_counters();
    print_json("gc_pressure", workers, elapsed, result, exit_st, expected);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


static int bench_spawn_collect(uint32_t workers) {
    tv_loaded_program* prog = create_program(2, 1);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 60, 1024),
            make_abc(CHAN_NEW, 10, 60, 0),
            make_ad(MOV_RI, 40, 0),
            make_ad(MOV_RI, 41, 10000),
            make_ad(MOV_RI, 42, 1),
            make_aj(FORII, 40, 4),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 10, 0),
            make_ad(PROC_START, 50, 0),
            make_aj(FORLI, 40, -4),
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 10000),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_aj(FORII, 0, 3),
            make_abc(CHAN_RECV, 20, 10, 21),
            make_abc(ADD_IU_RR, 3, 3, 20),
            make_aj(FORLI, 0, -3),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 60);
    }

    uint64_t expected = 10000ULL;
    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, 16384);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    tv_channel_debug_dump_counters();
    print_json("spawn_collect", workers, elapsed, result, exit_st, expected);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


static int bench_gc_throttle(uint32_t workers) {
    tv_loaded_program* prog = create_program(2, 1);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 50),
            make_ad(MOV_RI, 2, 1000),
            make_abc(MUL_IU_RR, 4, 1, 2),
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 5, 1),
            make_aj(FORII, 3, 6),
            make_ad(STR_EALLOC, 10, 0),
            make_ad(STR_EALLOC, 11, 0),
            make_ad(STR_EALLOC, 12, 0),
            make_ad(STR_EALLOC, 13, 0),
            make_ad(STR_EALLOC, 14, 0),
            make_aj(FORLI, 3, -6),
            make_ad(MOV_RI, 20, 1),
            make_abc(CHAN_SEND, 0, 21, 20),
            make_ad(MOV_RI, 22, 0),
            make_ad(FS_RET, 22, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 22);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 60, 1024),
            make_abc(CHAN_NEW, 10, 60, 0),
            make_ad(MOV_RI, 40, 0),
            make_ad(MOV_RI, 41, 50),
            make_ad(MOV_RI, 42, 1),
            make_aj(FORII, 40, 4),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 10, 0),
            make_ad(PROC_START, 50, 0),
            make_aj(FORLI, 40, -4),
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 50),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_aj(FORII, 0, 3),
            make_abc(CHAN_RECV, 20, 10, 21),
            make_abc(ADD_IU_RR, 3, 3, 20),
            make_aj(FORLI, 0, -3),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 60);
    }

    uint64_t expected = 50ULL;
    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    tv_channel_debug_dump_counters();
    print_json("gc_throttle", workers, elapsed, result, exit_st, expected);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


static int bench_chain_steady(uint32_t workers) {
    uint32_t depth = 100;
    uint32_t messages = 100000;

    tv_loaded_program* prog = create_program(3, 2);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 4, 0),
            make_abc(MOV_RR, 5, 2, 0),
            make_ad(MOV_RI, 6, 1),
            make_ad(MOV_RI, 9, 1),
            make_aj(FORII, 4, 4),
            make_abc(CHAN_RECV, 7, 0, 8),
            make_abc(ADD_IU_RR, 7, 7, 9),
            make_abc(CHAN_SEND, 1, 10, 7),
            make_aj(FORLI, 4, -4),
            make_ad(MOV_RI, 11, 0),
            make_ad(FS_RET, 11, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 3, 11);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 0),
            make_abc(MOV_RR, 4, 1, 0),
            make_ad(MOV_RI, 5, 1),
            make_aj(FORII, 3, 2),
            make_abc(CHAN_SEND, 0, 6, 3),
            make_aj(FORLI, 3, -2),
            make_ad(MOV_RI, 7, 0),
            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 7);
    }

    {
        uint32_t consts[] = { 1, 0 };

        uint16_t msgs_hi = messages / 1000;
        uint16_t msgs_lo = 1000;

        uint32_t code[] = {
            make_ad(MOV_RI, 15, msgs_hi),
            make_ad(MOV_RI, 16, msgs_lo),
            make_abc(MUL_IU_RR, 14, 15, 16),

            make_ad(MOV_RI, 13, 1),
            make_abc(CHAN_NEW, 10, 13, 0),
            make_abc(MOV_RR, 11, 10, 0),

            make_ad(MOV_RI, 20, 0),
            make_ad(MOV_RI, 21, depth),
            make_ad(MOV_RI, 22, 1),
            make_aj(FORII, 20, 8),
            make_abc(CHAN_NEW, 12, 13, 0),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 11, 0),
            make_abc(PROC_SET_ARG_CHAN, 50, 12, 1),
            make_abc(PROC_SET_ARG, 50, 14, 2),
            make_ad(PROC_START, 50, 0),
            make_abc(MOV_RR, 11, 12, 0),
            make_aj(FORLI, 20, -8),

            make_ad(PROC_SPAWN, 55, 2),
            make_abc(PROC_SET_ARG_CHAN, 55, 10, 0),
            make_abc(PROC_SET_ARG, 55, 14, 1),
            make_ad(PROC_START, 55, 0),

            make_ad(MOV_RI, 40, 0),
            make_abc(MOV_RR, 41, 14, 0),
            make_ad(MOV_RI, 42, 1),
            make_ad(MOV_RI, 43, 0),
            make_aj(FORII, 40, 3),
            make_abc(CHAN_RECV, 44, 11, 45),
            make_abc(ADD_IU_RR, 43, 43, 44),
            make_aj(FORLI, 40, -3),

            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 43, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 60);
    }

    uint64_t N = messages;
    uint64_t expected = N * (N - 1) / 2 + N * depth;

    uint32_t pid_cap = (depth + 16 < 256) ? 256 : depth + 16;

    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, pid_cap);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    double total_hops = (double)depth * messages;
    double ns_per_hop = (elapsed * 1e6) / total_hops;

    tv_channel_debug_dump_counters();

    printf("{\"bench\":\"chain_steady\",\"workers\":%u,\"elapsed_ms\":%.3f,"
           "\"result\":%llu,\"expected\":%llu,\"exit_status\":%u,"
           "\"pass\":%s,\"depth\":%u,\"messages\":%u,"
           "\"total_hops\":%.0f,\"ns_per_hop\":%.1f}\n",
           workers, elapsed,
           (unsigned long long)result, (unsigned long long)expected,
           exit_st,
           (result == expected && exit_st == 0) ? "true" : "false",
           depth, messages, total_hops, ns_per_hop);
    fflush(stdout);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}

static int bench_chain(uint32_t workers) {
    uint32_t depth = 1000;
    uint32_t messages = 1000;

    tv_loaded_program* prog = create_program(2, 1);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 4, 0),
            make_abc(MOV_RR, 5, 2, 0),
            make_ad(MOV_RI, 6, 1),
            make_ad(MOV_RI, 9, 1),
            make_aj(FORII, 4, 4),
            make_abc(CHAN_RECV, 7, 0, 8),
            make_abc(ADD_IU_RR, 7, 7, 9),
            make_abc(CHAN_SEND, 1, 10, 7),
            make_aj(FORLI, 4, -4),
            make_ad(MOV_RI, 11, 0),
            make_ad(FS_RET, 11, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 3, 11);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 14, messages),
            make_ad(MOV_RI, 13, 1),
            make_abc(CHAN_NEW, 10, 13, 0),
            make_abc(MOV_RR, 11, 10, 0),
            make_ad(MOV_RI, 20, 0),
            make_ad(MOV_RI, 21, depth),
            make_ad(MOV_RI, 22, 1),
            make_aj(FORII, 20, 8),
            make_abc(CHAN_NEW, 12, 13, 0),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG_CHAN, 50, 11, 0),
            make_abc(PROC_SET_ARG_CHAN, 50, 12, 1),
            make_abc(PROC_SET_ARG, 50, 14, 2),
            make_ad(PROC_START, 50, 0),
            make_abc(MOV_RR, 11, 12, 0),
            make_aj(FORLI, 20, -8),
            make_ad(MOV_RI, 30, 0),
            make_abc(MOV_RR, 31, 14, 0),
            make_ad(MOV_RI, 32, 1),
            make_aj(FORII, 30, 2),
            make_abc(CHAN_SEND, 10, 34, 30),
            make_aj(FORLI, 30, -2),
            make_ad(MOV_RI, 40, 0),
            make_abc(MOV_RR, 41, 14, 0),
            make_ad(MOV_RI, 42, 1),
            make_ad(MOV_RI, 43, 0),
            make_aj(FORII, 40, 3),
            make_abc(CHAN_RECV, 44, 11, 45),
            make_abc(ADD_IU_RR, 43, 43, 44),
            make_aj(FORLI, 40, -3),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 43, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 60);
    }

    uint64_t N = messages;
    uint64_t expected = N * (N - 1) / 2 + N * depth;

    uint32_t pid_cap = (depth + 16 < 256) ? 256 : depth + 16;

    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, pid_cap);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    double total_hops = (double)depth * messages;
    double ns_per_hop = (elapsed * 1e6) / total_hops;

    tv_channel_debug_dump_counters();
    printf("{\"bench\":\"chain\",\"workers\":%u,\"elapsed_ms\":%.3f,"
           "\"result\":%llu,\"expected\":%llu,\"exit_status\":%u,"
           "\"pass\":%s,\"depth\":%u,\"messages\":%u,"
           "\"total_hops\":%.0f,\"ns_per_hop\":%.1f}\n",
           workers, elapsed,
           (unsigned long long)result, (unsigned long long)expected,
           exit_st,
           (result == expected && exit_st == 0) ? "true" : "false",
           depth, messages, total_hops, ns_per_hop);
    fflush(stdout);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


static int bench_parallel_pingpong(uint32_t workers) {
    const uint32_t NUM_PAIRS = 100;
    const uint32_t ROUNDS_PER_PAIR = 10000;

    tv_loaded_program* prog = create_program(4, 3);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 4, 0),
            make_abc(MOV_RR, 5, 2, 0),
            make_ad(MOV_RI, 6, 1),
            make_aj(FORII, 4, 3),
            make_abc(CHAN_RECV, 7, 0, 8),
            make_abc(CHAN_SEND, 1, 9, 7),
            make_aj(FORLI, 4, -3),
            make_ad(MOV_RI, 10, 0),
            make_ad(FS_RET, 10, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 3, 10);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 13, 1),
            make_abc(CHAN_NEW, 10, 13, 0),
            make_abc(CHAN_NEW, 11, 13, 0),
            make_ad(PROC_SPAWN, 12, 1),
            make_abc(PROC_SET_ARG_CHAN, 12, 10, 0),
            make_abc(PROC_SET_ARG_CHAN, 12, 11, 1),
            make_abc(PROC_SET_ARG, 12, 0, 2),
            make_ad(PROC_START, 12, 0),
            make_ad(MOV_RI, 2, 0),
            make_abc(MOV_RR, 3, 0, 0),
            make_ad(MOV_RI, 4, 1),
            make_ad(MOV_RI, 5, 0),
            make_ad(MOV_RI, 14, 1),
            make_aj(FORII, 2, 4),
            make_abc(CHAN_SEND, 10, 17, 14),
            make_abc(CHAN_RECV, 15, 11, 16),
            make_abc(ADD_IU_RR, 5, 5, 15),
            make_aj(FORLI, 2, -4),
            make_abc(PROC_AWAIT, 18, 12, 19),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(CHAN_CLOSE, 11, 0),
            make_abc(CHAN_SEND, 1, 20, 5),
            make_ad(MOV_RI, 21, 0),
            make_ad(FS_RET, 21, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 2, 21);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 60, 1024),
            make_abc(CHAN_NEW, 10, 60, 0),
            make_ad(MOV_RI, 40, 0),
            make_abc(MOV_RR, 41, 1, 0),
            make_ad(MOV_RI, 42, 1),
            make_aj(FORII, 40, 5),
            make_ad(PROC_SPAWN, 50, 1),
            make_abc(PROC_SET_ARG, 50, 0, 0),
            make_abc(PROC_SET_ARG_CHAN, 50, 10, 1),
            make_ad(PROC_START, 50, 0),
            make_aj(FORLI, 40, -5),
            make_ad(MOV_RI, 30, 0),
            make_abc(MOV_RR, 31, 1, 0),
            make_ad(MOV_RI, 32, 1),
            make_ad(MOV_RI, 33, 0),
            make_aj(FORII, 30, 3),
            make_abc(CHAN_RECV, 20, 10, 21),
            make_abc(ADD_IU_RR, 33, 33, 20),
            make_aj(FORLI, 30, -3),
            make_ad(CHAN_CLOSE, 10, 0),
            make_ad(FS_RET, 33, 1),
        };
        build_function(&prog->functions[2], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 2, 60);
    }

    {
        uint32_t consts[] = { 2 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, ROUNDS_PER_PAIR),
            make_ad(MOV_RI, 11, NUM_PAIRS),
            make_ad(PROC_SPAWN, 12, 1),
            make_abc(PROC_SET_ARG, 12, 10, 0),
            make_abc(PROC_SET_ARG, 12, 11, 1),
            make_ad(PROC_START, 12, 0),
            make_abc(PROC_AWAIT, 13, 12, 14),
            make_abc(PROC_GET_RET, 15, 12, 0),
            make_ad(FS_RET, 15, 1),
        };
        build_function(&prog->functions[3], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 15);
    }

    uint64_t expected = (uint64_t)NUM_PAIRS * ROUNDS_PER_PAIR;
    uint32_t pid_cap = NUM_PAIRS * 2 + 64;

    double t0 = now_ms();
    uint8_t exit_st;
    tv_runtime* rt = tv_runtime_create(prog, workers, 4, pid_cap);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    exit_st = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    double elapsed = now_ms() - t0;

    tv_channel_debug_dump_counters();
    print_json("parallel_pingpong", workers, elapsed, result, exit_st, expected);
    free_program(prog);
    return (result == expected && exit_st == 0) ? 0 : 1;
}


int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr,
                "Usage: %s <bench> <workers>\n"
                "Benchmarks: pingpong many_to_one selective_recv "
                "gc_pressure spawn_collect gc_throttle "
                "chain chain_steady parallel_pingpong\n", argv[0]);
        return 1;
    }

    const char* bench = argv[1];
    uint32_t workers = (uint32_t)atoi(argv[2]);

    if (strcmp(bench, "pingpong") == 0)        return bench_pingpong(workers);
    if (strcmp(bench, "many_to_one") == 0)      return bench_many_to_one(workers);
    if (strcmp(bench, "selective_recv") == 0)    return bench_selective_recv(workers);
    if (strcmp(bench, "gc_pressure") == 0)       return bench_gc_pressure(workers);
    if (strcmp(bench, "spawn_collect") == 0)     return bench_spawn_collect(workers);
    if (strcmp(bench, "gc_throttle") == 0)       return bench_gc_throttle(workers);
    if (strcmp(bench, "chain") == 0)             return bench_chain(workers);
    if (strcmp(bench, "chain_steady") == 0)      return bench_chain_steady(workers);
    if (strcmp(bench, "parallel_pingpong") == 0) return bench_parallel_pingpong(workers);

    fprintf(stderr, "Unknown benchmark: %s\n", bench);
    return 1;
}
