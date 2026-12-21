
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_io_platform.h"
#include "../tcffi/tvffi_plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
#include <errno.h>
#include "tv_sock.h"
#include "tv_thread.h"


/* A completion port can only watch a socket, and the fd reaches the bytecode as
   a 16-bit immediate. */
static int make_ready_pair(tv_fd_t sv[2]) {
    if (tv_socketpair(sv) != 0) {
        printf("  FAILED: tv_socketpair: %d\n", tv_sock_errno());
        return 1;
    }
    if (tv_sock_set_nonblocking(sv[0], 1) != 0) {
        printf("  FAILED: tv_sock_set_nonblocking: %d\n", tv_sock_errno());
        tv_sock_close(sv[0]);
        tv_sock_close(sv[1]);
        return 1;
    }
    tv_io_attach((intptr_t)sv[0]);
    if (sv[0] > 0xFFFF || sv[1] > 0xFFFF) {
        printf("  FAILED: descriptor %lld exceeds the 16-bit immediate the test "
               "loads it with\n", (long long)sv[0]);
        tv_sock_close(sv[0]);
        tv_sock_close(sv[1]);
        return 1;
    }
    return 0;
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
    tv_runtime* rt = tv_runtime_create(prog, num_workers, 4, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}



static int test_reactor_wait_basic(void) {
    printf("\n=== IO Integration Test 1: REACTOR_WAIT basic ===\n");

    tv_fd_t pipefd[2];
    if (make_ready_pair(pipefd) != 0) return 1;

    tv_sock_send(pipefd[1], "test", 4);

    tv_loaded_program* prog = create_program(1, 0, 0);

    tv_fd_t read_fd = pipefd[0];

    uint32_t code[] = {
        make_ad(MOV_RI, 0, (uint16_t)read_fd),
        make_abc(REACTOR_WAIT, 0, 1, 0),
        make_ad(MOV_RI, 2, 42),
        make_ad(FS_RET, 2, 1),
    };
    build_function(&prog->functions[0], NULL, 0,
                   code, sizeof(code)/sizeof(code[0]), 0, 3);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);
    tv_sock_close(pipefd[0]);
    tv_sock_close(pipefd[1]);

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


typedef struct delayed_write_args {
    tv_fd_t fd;
    int delay_ms;
} delayed_write_args;

static void* delayed_write_thread(void* arg) {
    delayed_write_args* dwa = (delayed_write_args*)arg;
    tv_sleep_us(dwa->delay_ms * 1000);
    tv_sock_send(dwa->fd, "wake", 4);
    free(dwa);
    return NULL;
}

static int test_reactor_wait_delayed(void) {
    printf("\n=== IO Integration Test 2: REACTOR_WAIT with delayed wake ===\n");

    tv_fd_t pipefd[2];
    if (make_ready_pair(pipefd) != 0) return 1;

    delayed_write_args* dwa = malloc(sizeof(delayed_write_args));
    dwa->fd = pipefd[1];
    dwa->delay_ms = 100;
    tv_thread_t writer;
    tv_thread_create(&writer, delayed_write_thread, dwa, 0);

    tv_loaded_program* prog = create_program(1, 0, 0);
    tv_fd_t read_fd = pipefd[0];

    uint32_t code[] = {
        make_ad(MOV_RI, 0, (uint16_t)read_fd),
        make_abc(REACTOR_WAIT, 0, 1, 0),
        make_ad(MOV_RI, 2, 99),
        make_ad(FS_RET, 2, 1),
    };
    build_function(&prog->functions[0], NULL, 0,
                   code, sizeof(code)/sizeof(code[0]), 0, 3);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    tv_thread_join(writer, NULL);
    tv_sock_close(pipefd[0]);
    tv_sock_close(pipefd[1]);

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


static int test_multi_process_io(void) {
    printf("\n=== IO Integration Test 3: Multiple processes with IO ===\n");

    tv_fd_t pipes[3][2];
    for (int i = 0; i < 3; i++) {
        if (make_ready_pair(pipes[i]) != 0) {
            for (int j = 0; j < i; j++) {
                tv_sock_close(pipes[j][0]);
                tv_sock_close(pipes[j][1]);
            }
            return 1;
        }
    }

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_abc(REACTOR_WAIT, 0, 1, 0),
            make_ad(MOV_RI, 2, 1),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t consts[] = { 0 };
        tv_fd_t fd0 = pipes[0][0], fd1 = pipes[1][0], fd2 = pipes[2][0];

        uint32_t code[] = {
            make_ad(PROC_SPAWN, 10, 1),
            make_ad(MOV_RI, 0, (uint16_t)fd0),
            make_abc(PROC_SET_ARG, 10, 0, 0),
            make_ad(PROC_START, 10, 0),

            make_ad(PROC_SPAWN, 11, 1),
            make_ad(MOV_RI, 0, (uint16_t)fd1),
            make_abc(PROC_SET_ARG, 11, 0, 0),
            make_ad(PROC_START, 11, 0),

            make_ad(PROC_SPAWN, 12, 1),
            make_ad(MOV_RI, 0, (uint16_t)fd2),
            make_abc(PROC_SET_ARG, 12, 0, 0),
            make_ad(PROC_START, 12, 0),

            make_abc(PROC_AWAIT, 0, 10, 30),
            make_abc(PROC_AWAIT, 0, 11, 31),
            make_abc(PROC_AWAIT, 0, 12, 32),

            make_abc(PROC_GET_RET, 20, 10, 2),
            make_abc(PROC_GET_RET, 21, 11, 2),
            make_abc(PROC_GET_RET, 22, 12, 2),

            make_abc(ADD_IU_RR, 40, 20, 21),
            make_abc(ADD_IU_RR, 40, 40, 22),

            make_ad(FS_RET, 40, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 40);
    }

    delayed_write_args* dwa0 = malloc(sizeof(delayed_write_args));
    dwa0->fd = pipes[0][1]; dwa0->delay_ms = 50;
    delayed_write_args* dwa1 = malloc(sizeof(delayed_write_args));
    dwa1->fd = pipes[1][1]; dwa1->delay_ms = 80;
    delayed_write_args* dwa2 = malloc(sizeof(delayed_write_args));
    dwa2->fd = pipes[2][1]; dwa2->delay_ms = 120;

    tv_thread_t t0, t1, t2;
    tv_thread_create(&t0, delayed_write_thread, dwa0, 0);
    tv_thread_create(&t1, delayed_write_thread, dwa1, 0);
    tv_thread_create(&t2, delayed_write_thread, dwa2, 0);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    tv_thread_join(t0, NULL);
    tv_thread_join(t1, NULL);
    tv_thread_join(t2, NULL);

    for (int i = 0; i < 3; i++) {
        tv_sock_close(pipes[i][0]);
        tv_sock_close(pipes[i][1]);
    }

    printf("  Result: %lu (expected 3), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 3 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_rapid_io_spawn_die(void) {
    printf("\n=== IO Integration Test 4: Rapid IO spawn-die (50 processes) ===\n");

    tv_fd_t pipefd[2];
    if (make_ready_pair(pipefd) != 0) return 1;

    tv_sock_send(pipefd[1], "data", 4);

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_abc(REACTOR_WAIT, 0, 1, 0),
            make_ad(MOV_RI, 2, 1),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t consts[] = { 0 };
        tv_fd_t read_fd = pipefd[0];

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, 50),
            make_ad(MOV_RI, 52, 1),
            make_ad(MOV_RI, 7, 0),

            make_ad(FORII, 50, 9 + BCBIAS_J),

            make_ad(PROC_SPAWN, 10, 1),
            make_ad(MOV_RI, 0, (uint16_t)read_fd),
            make_abc(PROC_SET_ARG, 10, 0, 0),
            make_ad(PROC_START, 10, 0),
            make_abc(PROC_AWAIT, 0, 10, 30),
            make_abc(PROC_GET_RET, 20, 10, 2),
            make_abc(ADD_IU_RR, 7, 7, 20),

            make_ad(FORLI, 50, (uint16_t)(-9 + BCBIAS_J)),

            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 52);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    tv_sock_close(pipefd[0]);
    tv_sock_close(pipefd[1]);

    printf("  Result: %lu (expected 50), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 50 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_timer_deadlines(void) {
    printf("\n=== IO Integration Test 5: sleep deadlines and bounded waits ===\n");
    const uint64_t now = 5000000000ull;
    const uint64_t max_ms = 18446744073709ull;
    const uint64_t last = (UINT64_MAX - now) / 1000000u;
    const uint64_t due = tv_io_sleep_deadline_ns(now, 2);
    const long tick = 5000000L;

#define CHECK_TIMER(expr) do { if (!(expr)) { printf("  FAILED: %s\n", #expr); return 1; } } while (0)
    CHECK_TIMER(tv_io_sleep_deadline_ns(now, 0) == now);
    CHECK_TIMER(due == now + 2000000u);
    CHECK_TIMER(tv_io_timer_wait_ns(now, due, tick) == 2000000L);
    CHECK_TIMER(tv_io_timer_wait_ns(due - 1, due, tick) == 1);
    CHECK_TIMER(tv_io_timer_wait_ns(due, due, tick) == 0);
    CHECK_TIMER(tv_io_timer_wait_ns(due + 1, due, tick) == 0);
    CHECK_TIMER(tv_io_timer_wait_ms(now, due, 1) == 1);
    CHECK_TIMER(tv_io_timer_wait_ms(now, due, 3) == 2);
    CHECK_TIMER(tv_io_timer_wait_ms(due - 1000001u, due, 3) == 2);
    CHECK_TIMER(tv_io_timer_wait_ms(due - 1, due, 3) == 1);
    CHECK_TIMER(tv_io_timer_wait_ms(due, due, 3) == 0);
    CHECK_TIMER(tv_io_timer_wait_ms(due + 1, due, 3) == 0);

    CHECK_TIMER(tv_io_sleep_deadline_ns(now, last) == now + last * 1000000u);
    CHECK_TIMER(tv_io_sleep_deadline_ns(now, last + 1) == UINT64_MAX);
    CHECK_TIMER(tv_io_sleep_deadline_ns(now, max_ms) == UINT64_MAX);
    CHECK_TIMER(tv_io_sleep_deadline_ns(0, max_ms) == 18446744073709000000ull);
    CHECK_TIMER(tv_io_sleep_deadline_ns(0, max_ms + 1) == UINT64_MAX);
    CHECK_TIMER(tv_io_sleep_deadline_ns(now, UINT64_MAX) == UINT64_MAX);
    CHECK_TIMER(tv_io_timer_wait_ns(now, UINT64_MAX, tick) == tick);
    CHECK_TIMER(tv_io_timer_wait_ms(0, UINT64_MAX, 1) == 1);
    CHECK_TIMER(tv_io_timer_wait_ms(0, UINT64_MAX, UINT32_MAX) == UINT32_MAX - 1);
    CHECK_TIMER(tv_io_timer_wait_ms(UINT64_MAX - 1, UINT64_MAX, 1) == 1);
    CHECK_TIMER(tv_io_timer_wait_ms(UINT64_MAX, UINT64_MAX, 1) == 0);
#undef CHECK_TIMER
    printf("  PASSED\n");
    return 0;
}

int main(void) {
    printf("============================================\n");
    printf("   Type-V IO Integration Tests (T30)\n");
    printf("============================================\n");

    int failures = 0;

    failures += test_reactor_wait_basic();
    failures += test_reactor_wait_delayed();
    failures += test_multi_process_io();
    failures += test_rapid_io_spawn_die();
    failures += test_timer_deadlines();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All IO integration tests PASSED!\n");
    } else {
        printf("%d IO integration test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
