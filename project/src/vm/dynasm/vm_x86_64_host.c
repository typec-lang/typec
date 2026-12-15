/*
** DynASM x86_64 host -- compiles the DynASM runtime + generated encoder.
** Provides tv_dynasm_build() which assembles the VM interpreter at runtime.
*/

#include "dasm_proto.h"
#include "dasm_x86.h"
#include "../typev.h"
#include "../tv_process.h"

/* AUTO-GENERATED -- do not edit vm_x86_64_host.h directly.
 * Source: dynasm/vm_x86_64.dasc -> cmake --build . --target dynasm_gen
 * CMakeLists.txt copies the fresh build-dir vm_x86_64_gen.h here automatically. */
#include "vm_x86_64_host.h"

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <sys/mman.h>
#endif
#include <stdio.h>

/* Global label pointers -- written by dasm_encode() */
static void* glob_labels[GLOB__MAX];

/* The DynASM code region [base, base+size), recorded at build time. The SIGSEGV classifier
 * (vm_asm.c tv_null_trap_*) converts a null fault to a clean per-process error ONLY when the
 * faulting RIP lies inside it — a native interpreter handler, NOT a C helper / plugin (those
 * stay fatal). Anonymous rwx mmap, so dladdr is useless — record it. Mirrors vm_arm64_host.c. */
void*  tv_dynasm_code_base = NULL;
size_t tv_dynasm_code_size = 0;

void** tv_dynasm_build(void) {
    dasm_State* state;

    dasm_init(&state, DASM_MAXSECTION);
    dasm_setupglobal(&state, glob_labels, GLOB__MAX);
    dasm_setup(&state, build_actionlist);

    /* Emit all handlers */
    build_vm(&state);

    /* Link */
    size_t code_size;
    int rc = dasm_link(&state, &code_size);
    if (rc != 0) {
        fprintf(stderr, "typev: DynASM link failed: %d\n", rc);
        dasm_free(&state);
        return NULL;
    }

    /* Allocate executable memory (no MAP_JIT, no W^X protection) */
#if defined(_WIN32)
    void* code = VirtualAlloc(NULL, code_size, MEM_COMMIT | MEM_RESERVE,
                              PAGE_EXECUTE_READWRITE);
    if (!code) {
        fprintf(stderr, "typev: VirtualAlloc for DynASM code failed: %lu\n", GetLastError());
        dasm_free(&state);
        return NULL;
    }
#else
    void* code = mmap(NULL, code_size,
                      PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) {
        fprintf(stderr, "typev: mmap for DynASM code failed\n");
        dasm_free(&state);
        return NULL;
    }
#endif

    /* Encode into executable memory */
    rc = dasm_encode(&state, code);
    dasm_free(&state);
    if (rc != 0) {
        fprintf(stderr, "typev: DynASM encode failed: %d\n", rc);
#if defined(_WIN32)
        VirtualFree(code, 0, MEM_RELEASE);
#else
        munmap(code, code_size);
#endif
        return NULL;
    }
#if defined(_WIN32)
    FlushInstructionCache(GetCurrentProcess(), code, code_size);
#endif

    tv_dynasm_code_base = code;
    tv_dynasm_code_size = code_size;

    return glob_labels;
}
