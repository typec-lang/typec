
#include "tv_test_watchdog.h"
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_channel.h"
#include "../tvgc.h"
#include "../vm_asm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <signal.h>
#if defined(_WIN32)
#include <process.h>   /* _exit; the rest of unistd is not needed here */
#else
#include <unistd.h>
#endif
#include "tv_compat.h"

static volatile tv_runtime* g_diag_runtime = NULL;

static void diag_sigalrm_handler(int sig) {
    (void)sig;
    tv_runtime* rt = (tv_runtime*)g_diag_runtime;
    if (!rt) { _exit(142); }
    tv_pid_table* pt = &rt->pid_table;
    uint32_t cap = pt->capacity;
    uint32_t stuck = 0;
    fprintf(stderr, "\n=== STUCK SCAN (live_count=%u) ===\n",
            atomic_load(&rt->live_count));
    for (uint32_t i = 0; i < cap && i < 65536; i++) {
        tv_pid_entry* pe = &pt->entries[i];
        uint32_t redir = atomic_load_explicit(&pe->redirect_to,
                                               memory_order_relaxed);
        if (redir != i) continue;
        tv_process* proc = pe->proc;
        if (!proc) continue;
        uint8_t state = ps_state(tv_ps_load_relaxed(&proc->packed_state));
        if (state >= 6) continue;
        fprintf(stderr, "  PID %u: state=%u (%s)\n",
                proc->pid, state,
                state == 0 ? "READY" :
                state == 1 ? "RUNNING" :
                state == 2 ? "WAITING_CHAN" : "OTHER");
        if (state == 2) stuck++;
    }
    fprintf(stderr, "=== END: %u stuck ===\n", stuck);
    _exit(142);
}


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

    if (const_pool && const_count > 0) {
        memcpy(fn->memory, const_pool, const_count * sizeof(uint32_t));
    }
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
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        free(prog->functions[i].memory);
    }
    free(prog->functions);
    free(prog->globals);
    free(prog->strings);
    free(prog);
}

static uint64_t run_and_get_result(tv_loaded_program* prog,
                                    uint32_t num_workers,
                                    uint8_t* exit_status) {
    tv_runtime* rt = tv_runtime_create(prog, num_workers, 4, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}


static int test_basic_roundtrip(void) {
    printf("\n=== Test 1: Basic channel-through-channel round-trip ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 1, 0, 3),

            make_ad(MOV_RI, 2, 42),
            make_abc(CHAN_SEND, 1, 3, 2),

            make_ad(MOV_RI, 4, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 4);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 1),
            make_abc(CHAN_NEW, 0, 3, 0),

            make_abc(CHAN_NEW, 1, 3, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 4, 1),

            make_abc(CHAN_RECV, 5, 1, 4),

            make_abc(PROC_AWAIT, 6, 2, 4),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),

            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 6);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_send_recv_roundtrip(void) {
    printf("\n=== Test 2: Try-send/try-recv channel round-trip ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 1, 0, 3),

            make_ad(MOV_RI, 2, 42),
            make_abc(CHAN_SEND, 1, 3, 2),

            make_ad(MOV_RI, 4, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 4);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 1),
            make_abc(CHAN_NEW, 0, 3, 0),
            make_abc(CHAN_NEW, 1, 3, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_TRY_SEND, 0, 1, 4),

            make_abc(CHAN_RECV, 5, 1, 4),

            make_abc(PROC_AWAIT, 6, 2, 4),
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),

            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 6);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_multi_hop_forwarding(void) {
    printf("\n=== Test 3: Multi-hop forwarding (A -> B -> C) ===\n");

    tv_loaded_program* prog = create_program(3, 0, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 2, 0, 3),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 1, 3, 2),

            make_ad(MOV_RI, 4, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 4);
    }

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 1, 0, 3),

            make_ad(MOV_RI, 2, 99),
            make_abc(CHAN_SEND, 1, 3, 2),

            make_ad(MOV_RI, 4, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[2], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 4);
    }

    {
        uint32_t consts[] = { 2, 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 5, 1),
            make_abc(CHAN_NEW, 0, 5, 0),
            make_abc(CHAN_NEW, 1, 5, 0),
            make_abc(CHAN_NEW, 2, 5, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_abc(PROC_SET_ARG_CHAN, 3, 1, 1),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 2),
            make_abc(PROC_SET_ARG_CHAN, 4, 1, 0),
            make_ad(PROC_START, 4, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 6, 2),

            make_abc(CHAN_RECV, 7, 2, 6),

            make_abc(PROC_AWAIT, 8, 3, 6),
            make_abc(PROC_AWAIT, 8, 4, 6),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(CHAN_CLOSE, 2, 0),

            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[0], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 8);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 99), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 99 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_sender_dies_buffered(void) {
    printf("\n=== Test 4: Sender dies with buffered channel-value ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_NEW, 2, 1, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 3, 2),

            make_ad(MOV_RI, 4, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 4);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 1),
            make_abc(CHAN_NEW, 0, 3, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(PROC_AWAIT, 5, 2, 4),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 1, 0, 4),

            make_ad(MOV_RI, 5, 77),
            make_abc(CHAN_SEND, 1, 4, 5),
            make_abc(CHAN_RECV, 6, 1, 4),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),

            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 6);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 77), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 77 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_send_full(void) {
    printf("\n=== Test 5: Try-send failure (full channel) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 5, 1),
            make_abc(CHAN_NEW, 0, 5, 0),

            make_abc(CHAN_NEW, 1, 5, 0),

            make_abc(CHAN_NEW, 2, 5, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_TRY_SEND, 0, 1, 3),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_TRY_SEND, 0, 2, 4),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_TRY_RECV, 6, 0, 5),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(CHAN_CLOSE, 2, 0),
            make_ad(CHAN_CLOSE, 6, 0),

            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 6);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Status: %lu (expected %d = TV_CHAN_FULL), exit_status: %u\n",
           (unsigned long)result, TV_CHAN_FULL, exit_status);

    if (result == TV_CHAN_FULL && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_reply_channel_stress(void) {
    printf("\n=== Test 6: Reply channel pattern (5 workers) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 2, 1),
            make_abc(CHAN_NEW, 3, 2, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 4, 3),

            make_abc(CHAN_RECV, 5, 3, 4),

            make_ad(CHAN_CLOSE, 3, 0),

            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 5);
    }

    {
        uint32_t consts[] = { 1 };

        uint32_t code[] = {
            make_ad(MOV_RI, 1, 4),
            make_abc(CHAN_NEW, 0, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(MOV_RI, 9, 0),
            make_abc(PROC_SET_ARG, 2, 9, 1),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(MOV_RI, 9, 1),
            make_abc(PROC_SET_ARG, 3, 9, 1),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 1),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(MOV_RI, 9, 2),
            make_abc(PROC_SET_ARG, 4, 9, 1),
            make_ad(PROC_START, 4, 0),

            make_ad(PROC_SPAWN, 5, 1),
            make_abc(PROC_SET_ARG_CHAN, 5, 0, 0),
            make_ad(MOV_RI, 9, 3),
            make_abc(PROC_SET_ARG, 5, 9, 1),
            make_ad(PROC_START, 5, 0),

            make_ad(PROC_SPAWN, 6, 1),
            make_abc(PROC_SET_ARG_CHAN, 6, 0, 0),
            make_ad(MOV_RI, 9, 4),
            make_abc(PROC_SET_ARG, 6, 9, 1),
            make_ad(PROC_START, 6, 0),

            make_ad(MOV_RI, 7, 0),
            make_ad(MOV_RI, 8, 5),
            make_ad(MOV_RI, 12, 1),
            make_ad(MOV_RI, 13, 100),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 10, 0, 9),

            make_abc(ADD_IU_RR, 11, 13, 7),
            make_abc(CHAN_SEND, 10, 9, 11),

            make_ad(CHAN_CLOSE, 10, 0),

            make_abc(ADD_IU_RR, 7, 7, 12),

            make_abc(LT_I, 7, 8, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -9),

            make_ad(MOV_RI, 14, 0),

            make_abc(PROC_AWAIT, 20, 2, 9),
            make_abc(PROC_GET_RET, 15, 2, 5),
            make_abc(ADD_IU_RR, 14, 14, 15),

            make_abc(PROC_AWAIT, 20, 3, 9),
            make_abc(PROC_GET_RET, 16, 3, 5),
            make_abc(ADD_IU_RR, 14, 14, 16),

            make_abc(PROC_AWAIT, 20, 4, 9),
            make_abc(PROC_GET_RET, 17, 4, 5),
            make_abc(ADD_IU_RR, 14, 14, 17),

            make_abc(PROC_AWAIT, 20, 5, 9),
            make_abc(PROC_GET_RET, 18, 5, 5),
            make_abc(ADD_IU_RR, 14, 14, 18),

            make_abc(PROC_AWAIT, 20, 6, 9),
            make_abc(PROC_GET_RET, 19, 6, 5),
            make_abc(ADD_IU_RR, 14, 14, 19),

            make_ad(CHAN_CLOSE, 0, 0),

            make_ad(FS_RET, 14, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 20);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 510), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 510 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_blocked_sender_killed(void) {
    printf("\n=== Test 7: Blocked sender killed (channel value) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_NEW, 2, 1, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 3, 2),

            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 4, 0),
            make_abc(CHAN_NEW, 0, 4, 0),

            make_ad(MOV_RI, 4, 1),
            make_abc(CHAN_NEW, 1, 4, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_YIELD, 0, 0),
            make_ad(PROC_YIELD, 0, 0),

            make_ad(MOV_RI, 5, 1),
            make_abc(PROC_KILL, 2, 5, 0),

            make_abc(PROC_AWAIT, 5, 2, 4),

            make_ad(MOV_RI, 5, 88),
            make_abc(CHAN_SEND, 1, 4, 5),
            make_abc(CHAN_RECV, 6, 1, 4),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),

            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 6);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 88), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 88 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_blocked_sender_killed_synced(void) {
    printf("\n=== Test 7b: Blocked sender killed (barrier-synced park) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 4, 1),
            make_abc(CHAN_NEW, 3, 4, 0),

            make_ad(MOV_RI, 5, 99),
            make_abc(CHAN_SEND, 1, 6, 5),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 7, 3),

            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 7);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 8, 0),
            make_abc(CHAN_NEW, 0, 8, 0),

            make_ad(MOV_RI, 8, 1),
            make_abc(CHAN_NEW, 1, 8, 0),

            make_ad(MOV_RI, 8, 0),
            make_abc(CHAN_NEW, 4, 8, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_abc(PROC_SET_ARG_CHAN, 2, 4, 1),
            make_ad(PROC_START, 2, 0),

            make_abc(CHAN_RECV, 8, 4, 9),

            make_ad(PROC_YIELD, 0, 0),
            make_ad(PROC_YIELD, 0, 0),

            make_ad(MOV_RI, 8, 1),
            make_abc(PROC_KILL, 2, 8, 0),

            make_abc(PROC_AWAIT, 8, 2, 9),

            make_ad(MOV_RI, 8, 88),
            make_abc(CHAN_SEND, 1, 9, 8),
            make_abc(CHAN_RECV, 6, 1, 9),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(CHAN_CLOSE, 4, 0),

            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 9);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 88), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 88 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_transport_closed_blocked_sender(void) {
    printf("\n=== Test 8: Transport closed while sender blocked ===\n");

    tv_loaded_program* prog = create_program(3, 0, 0);

    {
        uint32_t code[] = {
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(MOV_RI, 1, 0),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[2], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 1);
    }

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 2);
    }

    {
        uint32_t consts[] = { 2, 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 4, 0),
            make_abc(CHAN_NEW, 0, 4, 0),

            make_ad(MOV_RI, 4, 1),
            make_abc(CHAN_NEW, 1, 4, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_abc(PROC_SET_ARG_CHAN, 2, 1, 1),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 2),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(PROC_START, 3, 0),

            make_abc(PROC_AWAIT, 5, 2, 4),
            make_abc(PROC_AWAIT, 5, 3, 4),

            make_ad(MOV_RI, 5, 77),
            make_abc(CHAN_SEND, 1, 4, 5),
            make_abc(CHAN_RECV, 6, 1, 4),

            make_ad(CHAN_CLOSE, 1, 0),

            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[0], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 6);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 77), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 77 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_buffer_drain_recursive(void) {
    printf("\n=== Test 9: Buffer drain recursive release ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_NEW, 2, 1, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 3, 2),

            make_ad(MOV_RI, 4, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 4);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 4),
            make_abc(CHAN_NEW, 0, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 1),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(PROC_START, 4, 0),

            make_abc(PROC_AWAIT, 5, 2, 1),
            make_abc(PROC_AWAIT, 5, 3, 1),
            make_abc(PROC_AWAIT, 5, 4, 1),

            make_ad(CHAN_CLOSE, 0, 0),

            make_ad(MOV_RI, 5, 1),
            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 5);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 1), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 1 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_reply_channel_stress_100(void) {
    printf("\n=== Test 10: Reply channel stress (100 workers) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 2, 1),
            make_abc(CHAN_NEW, 3, 2, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 4, 3),

            make_abc(CHAN_RECV, 5, 3, 4),

            make_abc(CHAN_SEND, 1, 4, 5),

            make_ad(CHAN_CLOSE, 3, 0),
            make_ad(MOV_RI, 6, 0),
            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 6);
    }

    {
        uint32_t consts[] = { 1 };

        uint32_t code[] = {
            make_ad(MOV_RI, 2, 128),
            make_abc(CHAN_NEW, 0, 2, 0),
            make_abc(CHAN_NEW, 1, 2, 0),

            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 4, 100),
            make_ad(MOV_RI, 5, 1),

            make_ad(PROC_SPAWN, 7, 1),
            make_abc(PROC_SET_ARG_CHAN, 7, 0, 0),
            make_abc(PROC_SET_ARG_CHAN, 7, 1, 1),
            make_ad(PROC_START, 7, 0),

            make_abc(ADD_IU_RR, 3, 3, 5),
            make_abc(LT_I, 3, 4, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -8),

            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 10, 1000),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 8, 0, 6),

            make_abc(ADD_IU_RR, 9, 10, 3),
            make_abc(CHAN_SEND, 8, 6, 9),
            make_ad(CHAN_CLOSE, 8, 0),

            make_abc(ADD_IU_RR, 3, 3, 5),
            make_abc(LT_I, 3, 4, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -9),

            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 11, 0),

            make_abc(CHAN_RECV, 12, 1, 6),
            make_abc(ADD_IU_RR, 11, 11, 12),

            make_abc(ADD_IU_RR, 3, 3, 5),
            make_abc(LT_I, 3, 4, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -6),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),

            make_ad(FS_RET, 11, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 12);
    }

    tv_runtime* rt = tv_runtime_create(prog, 4, 4, 256);
    g_diag_runtime = rt;
    TV_TEST_ALARM_ARM(diag_sigalrm_handler, 10);
    tv_runtime_wait(rt);
    TV_TEST_ALARM_CANCEL();
    g_diag_runtime = NULL;
    uint64_t result = rt->root_result.u64;
    uint8_t exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    free_program(prog);

    printf("  Sum: %lu (expected 104950), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 104950 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_dual_condvar_regression(void) {
    printf("\n=== Test 11: Dual condvar regression ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 10000),
            make_ad(MOV_RI, 2, 1),
            make_abc(ADD_IU_RR, 0, 0, 2),
            make_abc(LT_I, 0, 1, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -4),
            make_ad(MOV_RI, 0, 1),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_SPAWN, 1, 1),
            make_ad(PROC_SPAWN, 2, 1),
            make_ad(PROC_START, 0, 0),
            make_ad(PROC_START, 1, 0),
            make_ad(PROC_START, 2, 0),
            make_ad(MOV_RI, 3, 42),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }

    tv_runtime* rt = tv_runtime_create(prog, 4, 4, 256);
    g_diag_runtime = rt;
    TV_TEST_ALARM_ARM(diag_sigalrm_handler, 5);
    tv_runtime_wait(rt);
    TV_TEST_ALARM_CANCEL();
    g_diag_runtime = NULL;
    uint64_t result = rt->root_result.u64;
    uint8_t exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    free_program(prog);

    printf("  Result: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_preemption_fairness_regression(void) {
    printf("\n=== Test 12: Preemption fairness regression ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 77),
            make_abc(CHAN_SEND, 0, 3, 1),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_NEW, 0, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(MOV_RI, 5, 0),
            make_abc(CHAN_TRY_RECV, 4, 0, 3),
            make_abc(LT_I, 5, 3, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -4),

            make_abc(PROC_AWAIT, 3, 2, 3),
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 5);
    }

    tv_runtime* rt = tv_runtime_create(prog, 4, 4, 256);
    g_diag_runtime = rt;
    TV_TEST_ALARM_ARM(diag_sigalrm_handler, 5);
    tv_runtime_wait(rt);
    TV_TEST_ALARM_CANCEL();
    g_diag_runtime = NULL;
    uint64_t result = rt->root_result.u64;
    uint8_t exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    free_program(prog);

    printf("  Result: %lu (expected 77), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 77 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_recv_scalar_no_chanref(void) {
    printf("\n=== Test 13: Prefixed try-recv of a scalar records no channel ref ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_NEW, 0, 1, 0),

            make_ad(MOV_RI, 2, 42),
            make_abc(CHAN_SEND, 0, 3, 2),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_TRY_RECV, 4, 0, 5),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 5);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_recv_parked_sender_fallback(void) {
    printf("\n=== Test 14: Prefixed try-recv drains a parked sender (empty buffer) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 55),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 0),
            make_abc(CHAN_NEW, 0, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(MOV_RI, 6, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_TRY_RECV, 4, 0, 5),
            make_abc(LT_I, 6, 5, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -5),

            make_abc(PROC_AWAIT, 7, 2, 8),
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 8);
    }

    tv_runtime* rt = tv_runtime_create(prog, 2, 4, 256);
    g_diag_runtime = rt;
    TV_TEST_ALARM_ARM(diag_sigalrm_handler, 5);
    tv_runtime_wait(rt);
    TV_TEST_ALARM_CANCEL();
    g_diag_runtime = NULL;
    uint64_t result = rt->root_result.u64;
    uint8_t exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    free_program(prog);

    printf("  Result: %lu (expected 55), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 55 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_recv_foreign_handle_buffered(void) {
    printf("\n=== Test 16: Prefixed try-recv of an exported closure from the buffer ===\n");

    tv_loaded_program* prog = create_program(3, 0, 0);

    {
        /* the body of a `when` with a pointer capture: returns its array's first element */
        uint32_t code[] = {
            make_ad(MOV_RI, 2, 0),
            make_abc(ARRAY_GET_N_R, 3, 1, 2),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[2], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }

    {
        /* the closure's constants: envsize 1 at offset 1, then its function index */
        uint32_t consts[] = { 0x0101, 2 };
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 8),
            make_abc(ARRAY_ALLOC, 2, 1, 16),
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 4, 123),
            make_abc(ARRAY_SET_N_RR, 2, 3, 4),

            make_ad(CLOSURE_ALLOC, 3, 1),
            make_abc(CLOSURE_PUSH_ENV_PTR, 3, 2, 0),

            make_abc(CHAN_CH_PREFIX, 3, 0, 0),
            make_abc(CHAN_SEND, 0, 5, 3),

            make_ad(MOV_RI, 6, 0),
            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[1], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 1, 6);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_NEW, 0, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(MOV_RI, 6, 0),

            make_abc(CHAN_CH_PREFIX, 1, 0, 0),
            make_abc(CHAN_TRY_RECV, 4, 0, 5),
            make_abc(LT_I, 6, 5, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -5),

            make_abc(FS_CALL_CL, 8, 4, 0),

            make_abc(PROC_AWAIT, 9, 2, 10),
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 8, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    tv_runtime* rt = tv_runtime_create(prog, 2, 4, 256);
    g_diag_runtime = rt;
    TV_TEST_ALARM_ARM(diag_sigalrm_handler, 5);
    tv_runtime_wait(rt);
    TV_TEST_ALARM_CANCEL();
    g_diag_runtime = NULL;
    uint64_t result = rt->root_result.u64;
    uint8_t exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    free_program(prog);

    printf("  Result: %lu (expected 123), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 123 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_try_recv_foreign_handle_drained(void) {
    printf("\n=== Test 17: Prefixed try-recv drains a parked mode-1 sender ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 1, 0, 0),
            make_abc(CHAN_TRY_RECV, 0, 1, 2),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender = tv_process_create(rt, root, 0);
    int failed = 0;

    void* obj = tv_gc_alloc(sender->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)obj + 8, 0, 40);
    uint32_t h = tv_export_alloc(&sender->export_table, obj);

    uint32_t base = atomic_load_explicit(
        &rt->pid_table.entries[sender->pid].refcount, memory_order_acquire);

    /* what a blocking mode-1 send parks: the payload pin and the parking pin */
    tv_pid_ref_inc(&rt->pid_table, sender->pid);

    tv_channel* transport = tv_channel_create(1);

    const uint8_t STATUS_REG = 3;
    sender->core.base[STATUS_REG].u64 = 0xABCD;
    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.ptr = (uintptr_t)obj;
    n->export_handle = h;
    n->sender_pid = sender->pid;
    n->status_reg = STATUS_REG;
    n->is_inline = 1;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    atomic_store_explicit(&sender->blocked_channel, transport,
                          memory_order_relaxed);
    atomic_store_explicit(&sender->blocked_queue, &transport->senders,
                          memory_order_relaxed);
    wq_push(&transport->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)transport;
    {
        tv_packed_state_t ps = tv_ps_load(&root->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&root->packed_state, &ps, d)) break;
        }
    }
    root->core.single_step = 1;
    (void)tv_core_run(&root->core);
    root->core.single_step = 0;

    if (R[2].u64 != TV_CHAN_OK || R[0].ptr != (uintptr_t)obj) {
        printf("  FAILED: drain recv (status %llu)\n",
               (unsigned long long)R[2].u64);
        failed = 1;
    }
    if (atomic_load_explicit(&sender->blocked_channel,
                             memory_order_relaxed) != NULL) {
        printf("  FAILED: the pop left the blocked-channel field set\n");
        failed = 1;
    }
    if (root->num_foreign_refs != 1) {
        printf("  FAILED: no foreign reference recorded (%u)\n",
               root->num_foreign_refs);
        failed = 1;
    }
    uint32_t after = atomic_load_explicit(
        &rt->pid_table.entries[sender->pid].refcount, memory_order_acquire);
    if (after != base + 1) {
        printf("  FAILED: pin arithmetic off — payload pin or parking pin "
               "leaked (%u -> %u, want %u)\n", base + 2, after, base + 1);
        failed = 1;
    }
    if (ps_state(tv_ps_load(&sender->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: the drained sender was not woken\n");
        failed = 1;
    }
    if (sender->core.base[STATUS_REG].u64 != TV_CHAN_OK) {
        printf("  FAILED: the sender's status register was left unwritten "
               "(0x%llx)\n",
               (unsigned long long)sender->core.base[STATUS_REG].u64);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int park_select_send(tv_runtime* rt, tv_process* selector,
                            tv_channel* transport, tv_select_token* tok,
                            uint64_t value) {
    memset(tok, 0, sizeof *tok);
    tok->result_reg = 2;
    atomic_store_explicit(&tok->winner, -1, memory_order_relaxed);
    atomic_store_explicit(&tok->refcount, 2, memory_order_relaxed);
    atomic_store_explicit(&tok->epoch, 1, memory_order_relaxed);

    uint32_t saved_gen;
    {
        tv_packed_state_t ps = tv_ps_load(&selector->packed_state);
        tv_packed_state_t d;
        while (1) {
            d = ps_inc_select_gen(ps);
            d = ps_set_token(d, (uintptr_t)tok);
            d = ps_set_state(d, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&selector->packed_state, &ps, d)) break;
        }
        saved_gen = ps_select_gen(d);
    }

    tv_wait_node* n = tv_wait_node_alloc();
    memset(n, 0, sizeof *n);
    n->process = selector;
    n->select_token = tok;
    n->token_epoch = 1;
    n->select_gen = saved_gen;
    n->case_index = 0;
    n->value.u64 = value;
    n->export_handle = 0;
    n->sender_pid = 0;
    n->status_reg = tok->result_reg;
    tv_pid_ref_inc(&rt->pid_table, selector->pid);
    wq_push(&transport->senders, n);
    return 0;
}

static int test_try_recv_foreign_handle_buffered_pins(void) {
    printf("\n=== Test 20: Buffered real-handle slot drained with pin arithmetic ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 1, 0, 0),
            make_abc(CHAN_TRY_RECV, 0, 1, 2),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* owner = tv_process_create(rt, root, 0);
    int failed = 0;

    void* obj = tv_gc_alloc(owner->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)obj + 8, 0, 40);
    uint32_t h = tv_export_alloc(&owner->export_table, obj);

    uint32_t base = atomic_load_explicit(
        &rt->pid_table.entries[owner->pid].refcount, memory_order_acquire);

    /* the slot as a buffering send leaves it: value, handle, pid, one pin */
    tv_channel* transport = tv_channel_create(1);
    tv_pid_ref_inc(&rt->pid_table, owner->pid);
    transport->buffer[0].value.ptr = (uintptr_t)obj;
    transport->buffer[0].export_handle = h;
    transport->buffer[0].sender_pid = owner->pid;
    atomic_store_explicit(&transport->tail, 1, memory_order_relaxed);

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)transport;
    {
        tv_packed_state_t ps = tv_ps_load(&root->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&root->packed_state, &ps, d)) break;
        }
    }
    root->core.single_step = 1;
    (void)tv_core_run(&root->core);
    root->core.single_step = 0;

    if (R[2].u64 != TV_CHAN_OK || R[0].ptr != (uintptr_t)obj) {
        printf("  FAILED: buffered recv (status %llu)\n",
               (unsigned long long)R[2].u64);
        failed = 1;
    }
    if (root->num_foreign_refs != 1) {
        printf("  FAILED: no foreign reference recorded (%u)\n",
               root->num_foreign_refs);
        failed = 1;
    }
    uint32_t after = atomic_load_explicit(
        &rt->pid_table.entries[owner->pid].refcount, memory_order_acquire);
    if (after != base + 1) {
        printf("  FAILED: pin arithmetic off — the slot's pin leaked or the "
               "foreign pin is missing (%u -> %u, want %u)\n",
               base + 1, after, base + 1);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_try_recv_select_sender_fallback(void) {
    printf("\n=== Test 18: try-recv drains a select-parked sender (both surfaces) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 1, 0, 0),
            make_abc(CHAN_TRY_RECV, 0, 1, 2),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    int failed = 0;

    /* prefixed surface */
    tv_process* sel1 = tv_process_create(rt, root, 0);
    tv_channel* tr1 = tv_channel_create(1);
    tv_select_token* tok1 = tv_select_token_alloc();
    uint32_t base1 = atomic_load_explicit(
        &rt->pid_table.entries[sel1->pid].refcount, memory_order_acquire);
    park_select_send(rt, sel1, tr1, tok1, 77);

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)tr1;
    {
        tv_packed_state_t ps = tv_ps_load(&root->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&root->packed_state, &ps, d)) break;
        }
    }
    root->core.single_step = 1;
    (void)tv_core_run(&root->core);
    root->core.single_step = 0;

    if (R[2].u64 != TV_CHAN_OK || R[0].u64 != 77) {
        printf("  FAILED: prefixed drain (status %llu value %llu)\n",
               (unsigned long long)R[2].u64, (unsigned long long)R[0].u64);
        failed = 1;
    }
    if (atomic_load(&tok1->winner) != 0) {
        printf("  FAILED: prefixed drain did not claim the case (winner %d)\n",
               (int)atomic_load(&tok1->winner));
        failed = 1;
    }
    if (ps_state(tv_ps_load(&sel1->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: prefixed drain left the selector parked\n");
        failed = 1;
    }
    uint32_t after1 = atomic_load_explicit(
        &rt->pid_table.entries[sel1->pid].refcount, memory_order_acquire);
    if (after1 != base1) {
        printf("  FAILED: prefixed drain leaked the parking pin (%u -> %u)\n",
               base1 + 1, after1);
        failed = 1;
    }
    tv_select_token_release(tok1);

    /* assembler surface */
    tv_process* sel2 = tv_process_create(rt, root, 0);
    tv_channel* tr2 = tv_channel_create(1);
    tv_select_token* tok2 = tv_select_token_alloc();
    uint32_t base2 = atomic_load_explicit(
        &rt->pid_table.entries[sel2->pid].refcount, memory_order_acquire);
    park_select_send(rt, sel2, tr2, tok2, 88);

    R[1].ptr = (uintptr_t)tr2;
    tv_asm_chan_try_recv(&root->core, 0, 1, 2);

    if (R[2].u64 != TV_CHAN_OK || R[0].u64 != 88) {
        printf("  FAILED: asm drain (status %llu value %llu)\n",
               (unsigned long long)R[2].u64, (unsigned long long)R[0].u64);
        failed = 1;
    }
    if (atomic_load(&tok2->winner) != 0) {
        printf("  FAILED: asm drain did not claim the case (winner %d)\n",
               (int)atomic_load(&tok2->winner));
        failed = 1;
    }
    if (ps_state(tv_ps_load(&sel2->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: asm drain left the selector parked\n");
        failed = 1;
    }
    uint32_t after2 = atomic_load_explicit(
        &rt->pid_table.entries[sel2->pid].refcount, memory_order_acquire);
    if (after2 != base2) {
        printf("  FAILED: asm drain leaked the parking pin (%u -> %u)\n",
               base2 + 1, after2);
        failed = 1;
    }
    tv_select_token_release(tok2);

    tv_channel_release(tr1, rt);
    tv_channel_release(tr2, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_try_recv_channel_sentinel_fallback(void) {
    printf("\n=== Test 19: Prefixed try-recv drains a parked channel-send ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_TRY_RECV, 0, 1, 2),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender = tv_process_create(rt, root, 0);
    int failed = 0;

    tv_channel* transport = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t base = atomic_load_explicit(&payload->refcount, memory_order_acquire);

    atomic_fetch_add(&payload->refcount, 1);
    const uint8_t STATUS_REG = 3;
    sender->core.base[STATUS_REG].u64 = 0xABCD;
    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.ptr = (uintptr_t)payload;
    n->export_handle = TV_EXPORT_HANDLE_CHAN;
    n->sender_pid = 0;
    n->status_reg = STATUS_REG;
    n->is_inline = 1;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    atomic_store_explicit(&sender->blocked_channel, transport,
                          memory_order_relaxed);
    atomic_store_explicit(&sender->blocked_queue, &transport->senders,
                          memory_order_relaxed);
    wq_push(&transport->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)transport;
    {
        tv_packed_state_t ps = tv_ps_load(&root->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&root->packed_state, &ps, d)) break;
        }
    }
    root->core.single_step = 1;
    (void)tv_core_run(&root->core);
    root->core.single_step = 0;

    if (R[2].u64 != TV_CHAN_OK || R[0].ptr != (uintptr_t)payload) {
        printf("  FAILED: drain recv (status %llu)\n",
               (unsigned long long)R[2].u64);
        failed = 1;
    }
    if (ps_state(tv_ps_load(&sender->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: the drained sender was not woken\n");
        failed = 1;
    }
    if (sender->core.base[STATUS_REG].u64 != TV_CHAN_OK) {
        printf("  FAILED: the sender's status register was left unwritten "
               "(0x%llx)\n",
               (unsigned long long)sender->core.base[STATUS_REG].u64);
        failed = 1;
    }

    tv_proc_chan_release_all(root, rt);
    uint32_t after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: the drained channel was recorded nowhere, its ref "
               "leaked (%u -> %u, base %u)\n", base + 1, after, base);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_channel_release(payload, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}


int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== Channel-Through-Channel Integration Tests ===\n");

    int failures = 0;
    failures += test_basic_roundtrip();
    failures += test_try_send_recv_roundtrip();
    failures += test_multi_hop_forwarding();
    failures += test_sender_dies_buffered();
    failures += test_try_send_full();
    failures += test_reply_channel_stress();
    failures += test_blocked_sender_killed();
    failures += test_blocked_sender_killed_synced();
    failures += test_transport_closed_blocked_sender();
    failures += test_buffer_drain_recursive();
    failures += test_reply_channel_stress_100();
    failures += test_dual_condvar_regression();
    failures += test_preemption_fairness_regression();
    failures += test_try_recv_scalar_no_chanref();
    failures += test_try_recv_parked_sender_fallback();
    failures += test_try_recv_foreign_handle_buffered();
    failures += test_try_recv_foreign_handle_drained();
    failures += test_try_recv_foreign_handle_buffered_pins();
    failures += test_try_recv_select_sender_fallback();
    failures += test_try_recv_channel_sentinel_fallback();

    printf("\n=== Results: %d/%d passed ===\n",
           22 - failures, 22);

    return failures ? 1 : 0;
}
