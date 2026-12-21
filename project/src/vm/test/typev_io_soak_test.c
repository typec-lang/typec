
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_kill.h"
#include "../tv_io_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
#include <errno.h>
#include "tv_sock.h"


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



static int test_recycle_storm(void) {
    printf("\n=== Soak Test 1: Recycle storm (1000 IO processes, 4 workers) ===\n");

    tv_fd_t pipefd[2];
    if (make_ready_pair(pipefd) != 0) return 1;

    {
        uint8_t buf[1000];
        memset(buf, 1, 1000);
        long written = 0;
        while (written < 1000) {
            long n = tv_sock_send(pipefd[1], buf + written, (int)(1000 - written));
            if (n <= 0) break;
            written += n;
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
        tv_fd_t read_fd = pipefd[0];

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, 1000),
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

    printf("  Result: %lu (expected 1000), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 1000 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}



typedef struct {
    tv_runtime* rt;
    int         delay_ms;
    tv_fd_t     peer_fd;
} kill_helper_args;

enum { KILL_PARK_DEADLINE_MS = 60000 };

static tv_process* wait_for_fd_park(tv_runtime* rt) {
    for (int waited = 0; waited < KILL_PARK_DEADLINE_MS; waited++) {
        /* Only the child parks on the socket. Its internal slot depends
         * on the allocator. The peer stays open and silent until we act. */
        for (uint32_t pid = 0; pid < rt->pid_table.capacity; ++pid) {
            tv_process* p = tv_pid_lookup_exact_live(&rt->pid_table, pid);
            if (p && ps_state(tv_ps_load(&p->packed_state)) == TV_PROC_WAITING_FD) return p;
        }
        tv_sleep_us(1000);
    }
    return NULL;
}

static void* kill_helper_thread(void* arg) {
    kill_helper_args* ka = (kill_helper_args*)arg;
    tv_process* child = wait_for_fd_park(ka->rt);
    if (child) {
        tv_sleep_us(ka->delay_ms * 1000);
        tv_proc_kill(child, 1, ka->rt);
    } else {
        uint8_t byte = 1;
        tv_sock_send(ka->peer_fd, &byte, 1);
    }

    free(ka);
    return NULL;
}

static int test_kill_under_io(void) {
    printf("\n=== Soak Test 2: Kill under IO (50 iterations) ===\n");

    int failures = 0;

    for (int iter = 0; iter < 50; iter++) {
        tv_fd_t pipefd[2];
        if (make_ready_pair(pipefd) != 0) return 1;

        tv_loaded_program* prog = create_program(2, 1, 0);

        {
            uint32_t code[] = {
                make_abc(REACTOR_WAIT, 0, 1, 0),
                make_ad(MOV_RI, 2, 42),
                make_ad(FS_RET, 2, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 2);
        }

        {
            uint32_t consts[] = { 0 };
            tv_fd_t read_fd = pipefd[0];

            uint32_t code[] = {
                make_ad(PROC_SPAWN, 10, 1),
                make_ad(MOV_RI, 0, (uint16_t)read_fd),
                make_abc(PROC_SET_ARG, 10, 0, 0),
                make_ad(PROC_START, 10, 0),


                make_abc(PROC_AWAIT, 0, 10, 30),

                make_ad(FS_RET, 30, 1),
            };
            build_function(&prog->functions[1], consts, 1,
                           code, sizeof(code)/sizeof(code[0]), 0, 30);
        }

        tv_runtime* rt = tv_runtime_create(prog, 4, 4, 256);

        tv_sleep_us(20000);

        kill_helper_args* ka = malloc(sizeof(kill_helper_args));
        ka->rt = rt;
        ka->delay_ms = 10;
        ka->peer_fd = pipefd[1];
        tv_thread_t killer;
        tv_thread_create(&killer, kill_helper_thread, ka, 0);

        tv_runtime_wait(rt);

        uint64_t result = rt->root_result.u64;
        uint8_t exit_status = rt->root_exit_status;

        tv_thread_join(killer, NULL);

        tv_runtime_destroy(rt, 0);
        free_program(prog);
        tv_sock_close(pipefd[0]);
        tv_sock_close(pipefd[1]);

        if (exit_status != 0 || result != 1) {
            if (exit_status == 0 && result == 1) {
            } else {
                printf("  iter %d: unexpected result=%lu exit_status=%u\n",
                       iter, (unsigned long)result, exit_status);
                failures++;
            }
        }
    }

    if (failures == 0) {
        printf("  50/50 iterations clean teardown\n");
        printf("  PASSED\n");
    } else {
        printf("  %d/50 iterations FAILED\n", failures);
    }
    return failures > 0 ? 1 : 0;
}



static int test_recycle_storm_multi_fd(void) {
    printf("\n=== Soak Test 3: Recycle storm with multiple fds (200 pairs, 4 workers) ===\n");

    #define MULTI_FD_COUNT 200
    tv_fd_t pipes[MULTI_FD_COUNT][2];
    for (int i = 0; i < MULTI_FD_COUNT; i++) {
        if (make_ready_pair(pipes[i]) != 0) {
            for (int j = 0; j < i; j++) {
                tv_sock_close(pipes[j][0]);
                tv_sock_close(pipes[j][1]);
            }
            return 1;
        }
        uint8_t byte = 1;
        tv_sock_send(pipes[i][1], &byte, 1);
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

        tv_fd_t read_fd = pipes[0][0];
        for (int i = 1; i < MULTI_FD_COUNT; i++) {
            uint8_t byte = 1;
            tv_sock_send(pipes[0][1], &byte, 1);
        }

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, MULTI_FD_COUNT),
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

    for (int i = 0; i < MULTI_FD_COUNT; i++) {
        tv_sock_close(pipes[i][0]);
        tv_sock_close(pipes[i][1]);
    }

    printf("  Result: %lu (expected %d), exit_status: %u\n",
           (unsigned long)result, MULTI_FD_COUNT, exit_status);

    if (result == MULTI_FD_COUNT && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
    #undef MULTI_FD_COUNT
}



static int test_mixed_io_channel_chaos(void) {
    printf("\n=== Soak Test 4: Mixed IO + channel (100 pairs, 4 workers) ===\n");

    tv_fd_t pipefd[2];
    if (make_ready_pair(pipefd) != 0) return 1;

    {
        uint8_t buf[100];
        memset(buf, 1, 100);
        tv_sock_send(pipefd[1], buf, 100);
    }

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_abc(REACTOR_WAIT, 0, 3, 0),
            make_ad(MOV_RI, 4, 7),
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
        tv_fd_t read_fd = pipefd[0];

        uint32_t code[] = {
            make_ad(MOV_RI, 50, 0),
            make_ad(MOV_RI, 51, 100),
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

    printf("  Result: %lu (expected 700), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 700 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


int main(void) {
    /* Unbuffered: a soak test that hangs loses its buffer when the harness
       kills it, and then says nothing about which case it was in. */
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("============================================\n");
    printf("   Type-V IO Soak Tests (T32)\n");
    printf("============================================\n");

    int failures = 0;
    const char* only = getenv("TEST_ONLY");

    if (!only || strcmp(only, "1") == 0) failures += test_recycle_storm();
    if (!only || strcmp(only, "2") == 0) failures += test_kill_under_io();
    if (!only || strcmp(only, "3") == 0) failures += test_recycle_storm_multi_fd();
    if (!only || strcmp(only, "4") == 0) failures += test_mixed_io_channel_chaos();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All IO soak tests PASSED!\n");
    } else {
        printf("%d IO soak test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
