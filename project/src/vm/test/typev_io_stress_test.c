
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_io_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
#include <errno.h>
#include "tv_sock.h"
#include <fcntl.h>
#include "tv_thread.h"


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



typedef struct {
    int     fd;
    int     delay_ms;
    int     iterations;
} delayed_multi_write_args;

/* Same socket pair as the integration tests, and for the same reason: a
 * completion port cannot attach to a CRT pipe handle, and readiness on a socket
 * is what REACTOR_WAIT waits on everywhere. Only the read end goes
 * non-blocking, matching the pipe version. */
static int make_pair(tv_fd_t pair[2]) {
    if (tv_socketpair(pair) != 0) return -1;
    if (tv_sock_set_nonblocking(pair[0], 1) != 0) return -1;
    tv_io_attach((intptr_t)pair[0]);
    /* The fd travels into the bytecode as a 16-bit immediate. A POSIX descriptor
       is a small table index and always fits; a Windows SOCKET is a kernel handle
       and need not, and the truncation would silently name a different socket. */
    if (pair[0] > 0xFFFF || pair[1] > 0xFFFF) return -1;
    return 0;
}


static void* delayed_multi_write_thread(void* arg) {
    delayed_multi_write_args* dwa = (delayed_multi_write_args*)arg;
    for (int i = 0; i < dwa->iterations; i++) {
        tv_sleep_us(dwa->delay_ms * 1000);
        uint8_t byte = 1;
        tv_sock_send(dwa->fd, &byte, 1);
    }
    free(dwa);
    return NULL;
}

static int test_park_flush(void) {
    printf("\n=== IO Stress Test 1: Park-flush (100 iterations, 4 workers) ===\n");

    tv_fd_t pipefd[2];
    if (make_pair(pipefd) != 0) { printf("  FAILED: socketpair\n"); return 1; }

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
        int read_fd = (int)pipefd[0];

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, 100),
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

    delayed_multi_write_args* dwa = malloc(sizeof(delayed_multi_write_args));
    dwa->fd = pipefd[1];
    dwa->delay_ms = 1;
    dwa->iterations = 100;
    tv_thread_t writer;
    tv_thread_create(&writer, delayed_multi_write_thread, dwa, 0);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    tv_thread_join(writer, NULL);
    tv_sock_close(pipefd[0]);
    tv_sock_close(pipefd[1]);

    printf("  Result: %lu (expected 100), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 100 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}



static int test_channel_io_interleave(void) {
    printf("\n=== IO Stress Test 2: Channel + IO interleave (20 iterations) ===\n");

    tv_fd_t pipefd[2];
    if (make_pair(pipefd) != 0) { printf("  FAILED: socketpair\n"); return 1; }

    {
        uint8_t buf[20];
        memset(buf, 1, 20);
        tv_sock_send(pipefd[1], buf, 20);
    }

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_abc(REACTOR_WAIT, 0, 3, 0),
            make_ad(MOV_RI, 4, 42),
            make_abc(CHAN_SEND, 1, 3, 4),
            make_ad(MOV_RI, 2, 0),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 4);
    }

    {
        uint32_t code[] = {
            make_abc(CHAN_RECV, 2, 0, 3),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 1, 0 };
        int read_fd = (int)pipefd[0];

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, 20),
            make_ad(MOV_RI, 52, 1),
            make_ad(MOV_RI, 7, 0),

            make_ad(FORII, 50, 16 + BCBIAS_J),

            make_ad(MOV_RI, 16, 0),
            make_abc(CHAN_NEW, 15, 16, 0),

            make_ad(PROC_SPAWN, 10, 1),
            make_ad(MOV_RI, 0, (uint16_t)read_fd),
            make_abc(PROC_SET_ARG, 10, 0, 0),
            make_abc(PROC_SET_ARG_CHAN, 10, 15, 1),

            make_ad(PROC_SPAWN, 11, 2),
            make_abc(PROC_SET_ARG_CHAN, 11, 15, 0),

            make_ad(PROC_START, 10, 0),
            make_ad(PROC_START, 11, 0),

            make_abc(PROC_AWAIT, 0, 10, 30),
            make_abc(PROC_AWAIT, 0, 11, 31),
            make_abc(PROC_GET_RET, 20, 11, 2),
            make_abc(ADD_IU_RR, 7, 7, 20),

            make_ad(FORLI, 50, (uint16_t)(-16 + BCBIAS_J)),

            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 52);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    tv_sock_close(pipefd[0]);
    tv_sock_close(pipefd[1]);

    printf("  Result: %lu (expected 840), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 840 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}



static int test_rapid_multi_worker_spawn_die(void) {
    printf("\n=== IO Stress Test 3: Rapid spawn-die (200 processes, 4 workers) ===\n");

    tv_fd_t pipefd[2];
    if (make_pair(pipefd) != 0) { printf("  FAILED: socketpair\n"); return 1; }

    {
        uint8_t buf[200];
        memset(buf, 1, 200);
        tv_sock_send(pipefd[1], buf, 200);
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
        int read_fd = (int)pipefd[0];

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, 200),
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
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    tv_sock_close(pipefd[0]);
    tv_sock_close(pipefd[1]);

    printf("  Result: %lu (expected 200), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 200 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}



#define PARALLEL_IO_COUNT 10

static void* parallel_write_thread(void* arg) {
    tv_fd_t* fds = (tv_fd_t*)arg;
    tv_sleep_us(30000);
    for (int i = 0; i < PARALLEL_IO_COUNT; i++) {
        uint8_t byte = 1;
        tv_sock_send(fds[i], &byte, 1);
    }
    return NULL;
}

static int test_parallel_io(void) {
    printf("\n=== IO Stress Test 4: Parallel IO (%d children, 4 workers) ===\n",
           PARALLEL_IO_COUNT);

    tv_fd_t pipes[PARALLEL_IO_COUNT][2];
    tv_fd_t write_fds[PARALLEL_IO_COUNT];
    for (int i = 0; i < PARALLEL_IO_COUNT; i++) {
        if (make_pair(pipes[i]) != 0) { printf("  FAILED: socketpair\n"); return 1; }
        write_fds[i] = pipes[i][1];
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

        uint32_t code[4 * PARALLEL_IO_COUNT + 4 * PARALLEL_IO_COUNT + 2];
        int pc = 0;

        code[pc++] = make_ad(MOV_RI, 7, 0);

        for (int i = 0; i < PARALLEL_IO_COUNT; i++) {
            int handle_reg = 10 + i;
            code[pc++] = make_ad(PROC_SPAWN, handle_reg, 1);
            code[pc++] = make_ad(MOV_RI, 0, (uint16_t)pipes[i][0]);
            code[pc++] = make_abc(PROC_SET_ARG, handle_reg, 0, 0);
            code[pc++] = make_ad(PROC_START, handle_reg, 0);
        }

        for (int i = 0; i < PARALLEL_IO_COUNT; i++) {
            int handle_reg = 10 + i;
            int ret_reg = 30 + i;
            code[pc++] = make_abc(PROC_AWAIT, 0, handle_reg, 40);
            code[pc++] = make_abc(PROC_GET_RET, ret_reg, handle_reg, 2);
            code[pc++] = make_abc(ADD_IU_RR, 7, 7, ret_reg);
        }

        code[pc++] = make_ad(FS_RET, 7, 1);

        build_function(&prog->functions[1], consts, 1, code, pc, 0, 52);
    }

    tv_thread_t writer;
    tv_thread_create(&writer, parallel_write_thread, write_fds, 0);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    tv_thread_join(writer, NULL);
    for (int i = 0; i < PARALLEL_IO_COUNT; i++) {
        tv_sock_close(pipes[i][0]);
        tv_sock_close(pipes[i][1]);
    }

    printf("  Result: %lu (expected %d), exit_status: %u\n",
           (unsigned long)result, PARALLEL_IO_COUNT, exit_status);

    if (result == PARALLEL_IO_COUNT && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}



#define BURST_COUNT 50

static int test_burst_spawn(void) {
    printf("\n=== IO Stress Test 5: Burst spawn (%d children, 4 workers) ===\n",
           BURST_COUNT);

    tv_fd_t pipefd[2];
    if (make_pair(pipefd) != 0) { printf("  FAILED: socketpair\n"); return 1; }

    {
        uint8_t buf[BURST_COUNT];
        memset(buf, 1, BURST_COUNT);
        tv_sock_send(pipefd[1], buf, BURST_COUNT);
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
        int read_fd = (int)pipefd[0];

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, BURST_COUNT),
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
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    tv_sock_close(pipefd[0]);
    tv_sock_close(pipefd[1]);

    printf("  Result: %lu (expected %d), exit_status: %u\n",
           (unsigned long)result, BURST_COUNT, exit_status);

    if (result == BURST_COUNT && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


int main(void) {
    /* Unbuffered: these tests can hang by design, and a hang that loses the
       buffer tells you nothing about which one it was. */
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("============================================\n");
    printf("   Type-V IO Stress Tests (T31)\n");
    printf("============================================\n");

    int failures = 0;
    const char* only = getenv("TEST_ONLY");

    if (!only || strcmp(only, "1") == 0) failures += test_park_flush();
    if (!only || strcmp(only, "2") == 0) failures += test_channel_io_interleave();
    if (!only || strcmp(only, "3") == 0) failures += test_rapid_multi_worker_spawn_die();
    if (!only || strcmp(only, "4") == 0) failures += test_parallel_io();
    if (!only || strcmp(only, "5") == 0) failures += test_burst_spawn();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All IO stress tests PASSED!\n");
    } else {
        printf("%d IO stress test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
