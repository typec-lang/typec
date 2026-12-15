
#include "tv_test_watchdog.h"
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_channel.h"
#include "../tvgc.h"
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
    }
    fprintf(stderr, "=== END ===\n");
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


static int test_select_recv_ch_fast_path(void) {
    printf("\n=== Test 1: Select recv channel (fast path) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 2),
            make_abc(CHAN_NEW, 0, 10, 0),
            make_ad(MOV_RI, 10, 1),
            make_abc(CHAN_NEW, 1, 10, 0),

            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 5, 1),

            make_ad(SELECT_BEGIN, 8, 1),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(SELECT_ADD_RECV, 8, 0, 2),
            make_ad(SELECT_WAIT, 8, 0),

            make_ad(MOV_RI, 3, 42),
            make_abc(CHAN_SEND, 2, 5, 3),
            make_abc(CHAN_RECV, 4, 2, 5),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_select_send_ch_fast_path(void) {
    printf("\n=== Test 2: Select send channel (fast path) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 1, 0, 3),
            make_ad(MOV_RI, 2, 99),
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
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),
            make_ad(MOV_RI, 10, 1),
            make_abc(CHAN_NEW, 1, 10, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(SELECT_BEGIN, 8, 1),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(SELECT_ADD_SEND, 8, 0, 1),
            make_ad(SELECT_WAIT, 8, 0),

            make_abc(PROC_AWAIT, 6, 2, 9),

            make_abc(CHAN_RECV, 4, 1, 5),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 99), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 99 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_select_recv_ch_slow_path(void) {
    printf("\n=== Test 3: Select recv channel (slow path) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 3, 1),
            make_ad(MOV_RI, 4, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 4);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),
            make_abc(CHAN_NEW, 1, 10, 0),
            make_ad(MOV_RI, 10, 1),
            make_abc(CHAN_NEW, 2, 10, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 1, 0),
            make_abc(PROC_SET_ARG_CHAN, 3, 2, 1),
            make_ad(PROC_START, 3, 0),

            make_ad(SELECT_BEGIN, 8, 2),
            make_abc(SELECT_ADD_RECV, 8, 0, 20),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(SELECT_ADD_RECV, 8, 1, 21),
            make_ad(SELECT_WAIT, 8, 0),

            make_abc(PROC_AWAIT, 6, 3, 9),

            make_ad(MOV_RI, 22, 55),
            make_abc(CHAN_SEND, 21, 5, 22),
            make_abc(CHAN_RECV, 23, 21, 5),

            make_ad(MOV_RI, 25, 100),
            make_abc(MUL_IU_RR, 26, 8, 25),
            make_abc(ADD_IU_RR, 26, 26, 23),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(CHAN_CLOSE, 2, 0),
            make_ad(FS_RET, 26, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 26);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 155), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 155 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_select_send_ch_loser_rollback(void) {
    printf("\n=== Test 4: Select SEND_CH loser refcount rollback ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),
            make_abc(CHAN_NEW, 1, 10, 0),
            make_ad(MOV_RI, 10, 1),
            make_abc(CHAN_NEW, 2, 10, 0),
            make_abc(CHAN_NEW, 3, 10, 0),

            make_ad(PROC_SPAWN, 4, 1),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(PROC_START, 4, 0),

            make_ad(SELECT_BEGIN, 8, 2),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(SELECT_ADD_SEND, 8, 0, 2),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(SELECT_ADD_SEND, 8, 1, 3),
            make_ad(SELECT_WAIT, 8, 0),

            make_abc(PROC_AWAIT, 6, 4, 9),

            make_ad(MOV_RI, 20, 88),
            make_abc(CHAN_SEND, 3, 5, 20),
            make_abc(CHAN_RECV, 21, 3, 5),

            make_ad(MOV_RI, 25, 1000),
            make_abc(MUL_IU_RR, 26, 8, 25),
            make_abc(ADD_IU_RR, 26, 26, 21),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(CHAN_CLOSE, 2, 0),
            make_ad(CHAN_CLOSE, 3, 0),
            make_ad(FS_RET, 26, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 26);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 88), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 88 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_select_send_ch_slow_path(void) {
    printf("\n=== Test 5: Select send channel (slow path) ===\n");

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_RECV, 1, 0, 3),
            make_ad(MOV_RI, 2, 66),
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
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),
            make_ad(MOV_RI, 10, 1),
            make_abc(CHAN_NEW, 1, 10, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(SELECT_BEGIN, 8, 1),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(SELECT_ADD_SEND, 8, 0, 1),
            make_ad(SELECT_WAIT, 8, 0),

            make_abc(PROC_AWAIT, 6, 2, 9),

            make_abc(CHAN_RECV, 4, 1, 5),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 66), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 66 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_select_reply_channel_stress(void) {
    const int N = 10;
    printf("\n=== Test 6: Reply channel stress via select (%d workers) ===\n", N);

    tv_loaded_program* prog = create_program(2, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 1),
            make_abc(CHAN_NEW, 2, 10, 0),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(CHAN_SEND, 0, 3, 2),
            make_abc(CHAN_RECV, 4, 2, 3),
            make_ad(CHAN_CLOSE, 2, 0),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 10);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, N),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(MOV_RI, 20, 0),
            make_ad(MOV_RI, 21, N),

            make_ad(PROC_SPAWN, 23, 1),
            make_abc(PROC_SET_ARG_CHAN, 23, 0, 0),
            make_ad(PROC_START, 23, 0),
            make_abc(ADD_IU_RI, 20, 20, 1),
            make_abc(LT_I, 20, 21, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -7),

            make_ad(MOV_RI, 20, 0),
            make_ad(MOV_RI, 26, 0),

            make_ad(SELECT_BEGIN, 8, 1),
            make_abc(CHAN_CH_PREFIX, 0, 0, 0),
            make_abc(SELECT_ADD_RECV, 8, 0, 27),
            make_ad(SELECT_WAIT, 8, 0),

            make_abc(CHAN_SEND, 27, 5, 20),
            make_ad(CHAN_CLOSE, 27, 0),

            make_abc(ADD_IU_RR, 26, 26, 20),
            make_abc(ADD_IU_RI, 20, 20, 1),
            make_abc(LT_I, 20, 21, 0),
            make_aj(JMP, 0, 1),
            make_aj(JMP, 0, -11),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 26, 1),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 30);
    }

    TV_TEST_ALARM_HANDLER(diag_sigalrm_handler);
    tv_runtime* rt = tv_runtime_create(prog, 4, 4, 256);
    g_diag_runtime = rt;
    TV_TEST_ALARM_SET(10);
    tv_runtime_wait(rt);
    TV_TEST_ALARM_SET(0);
    g_diag_runtime = NULL;
    uint64_t result = rt->root_result.u64;
    uint8_t exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    free_program(prog);

    uint64_t expected = (uint64_t)N * (N - 1) / 2;
    printf("  Sum: %lu (expected %lu), exit_status: %u\n",
           (unsigned long)result, (unsigned long)expected, exit_status);

    if (result == expected && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_select_add_send_mode1_refused(void) {
    printf("\n=== Test 7: prefixed mode-1 SELECT_ADD_SEND is refused ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = {
            make_ad(SELECT_BEGIN, 8, 1),
            make_abc(CHAN_CH_PREFIX, 1, 0, 0),
            make_abc(SELECT_ADD_SEND, 8, 9, 10),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* proc = rt->root_process;
    int failed = 0;

    tv_channel* ch = tv_channel_create(1);
    void* payload = tv_gc_alloc(proc->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)payload + 8, 0, 40);
    uint8_t saved_type = ((tv_obj_header*)payload)->type;

    tv_reg* R = proc->core.base;
    R[9].ptr = (uintptr_t)ch;           /* transport channel (SEND operand b) */
    R[10].ptr = (uintptr_t)payload;     /* the value being sent (operand c) */

    /* single-step SELECT_BEGIN then CHAN_CH_PREFIX (consumes SELECT_ADD_SEND);
       NEXT clears single_step after each op, so re-arm it every iteration and
       stop before FS_RET */
    {
        tv_packed_state_t ps = tv_ps_load(&proc->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&proc->packed_state, &ps, d)) break;
        }
    }
    int rc = 0;
    for (int i = 0; i < 2; i++) {
        proc->core.single_step = 1;
        rc = tv_core_run(&proc->core);
    }
    proc->core.single_step = 0;

    tv_select_ctx* ctx = &proc->inline_select_ctx;
    if (rc != TV_RUN_ERROR) {
        printf("  FAILED: a mode-1 select send was accepted (rc %d)\n", rc);
        failed = 1;
    }
    if (ctx->armed || ctx->token || ctx->num_cases != 0) {
        printf("  FAILED: the refused select was not abandoned (armed %u, token %p, cases %u)\n",
               ctx->armed, (void*)ctx->token, ctx->num_cases);
        failed = 1;
    }
    if (tv_export_live_count(&proc->export_table) != 0) {
        printf("  FAILED: the refused send minted an export (%u live)\n",
               tv_export_live_count(&proc->export_table));
        failed = 1;
    }
    if (((tv_obj_header*)payload)->type != saved_type) {
        printf("  FAILED: the refusal corrupted the payload's object header "
               "(%u -> %u)\n", saved_type, ((tv_obj_header*)payload)->type);
        failed = 1;
    }

    if (ctx->token) tv_select_token_release(ctx->token);
    tv_channel_release(ch, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_select_send_ch_close_wins_releases(void) {
    printf("\n=== Test 8: close claiming a SEND_CH case releases its ref ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* selector = tv_process_create(rt, rt->root_process, 0);
    int failed = 0;

    tv_channel* transport = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t base = atomic_load_explicit(&payload->refcount, memory_order_acquire);

    /* park a select SEND_CH case on the transport, as tv_select_wait_slow
       does: token + matching gen, node with the sentinel handle and the
       payload as its value; +1 on the payload from SELECT_ADD_SEND */
    atomic_fetch_add(&payload->refcount, 1);
    tv_select_token* tok = tv_select_token_alloc();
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
    n->value.ptr = (uintptr_t)payload;
    n->export_handle = TV_EXPORT_HANDLE_CHAN;
    n->sender_pid = 0;
    n->status_reg = tok->result_reg;
    tv_pid_ref_inc(&rt->pid_table, selector->pid);
    wq_push(&transport->senders, n);

    /* close claims the case as winner; no receiver adopted the channel */
    tv_channel_close(transport, rt);

    uint32_t after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: the close-claimed SEND_CH case leaked its ref "
               "(%u -> %u, base %u)\n", base + 1, after, base);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_channel_release(payload, rt);
    tv_select_token_release(tok);          /* the selector's own reference */
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== V2 Select Channel-Through-Channel Integration Tests ===\n");

    int failures = 0;
    failures += test_select_recv_ch_fast_path();
    failures += test_select_send_ch_fast_path();
    failures += test_select_recv_ch_slow_path();
    failures += test_select_send_ch_loser_rollback();
    failures += test_select_send_ch_slow_path();
    failures += test_select_reply_channel_stress();
    failures += test_select_add_send_mode1_refused();
    failures += test_select_send_ch_close_wins_releases();

    printf("\n=== Results: %d/%d passed ===\n", 8 - failures, 8);
    return failures ? 1 : 0;
}
