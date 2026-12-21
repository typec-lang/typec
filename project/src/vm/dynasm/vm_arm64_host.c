/*
** DynASM ARM64 host — compiles the DynASM runtime + generated encoder.
** Provides tv_dynasm_build() which assembles the VM interpreter at runtime.
*/

#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>

/* DynASM extern resolver — maps `bl extern NAME` to a C function address. Defined below (after the
** generated extnames[]); forward-declared so dasm_arm64.h::dasm_encode can call it via DASM_EXTERN. */
static int tv_dasm_extern(void *ctx, unsigned char *addr, unsigned int idx, int type);
#define DASM_EXTERN(ctx, addr, idx, type) tv_dasm_extern((ctx), (addr), (idx), (type))

#include "dasm_proto.h"
#include "dasm_arm64.h"
#include "../typev.h"
#include "../tv_process.h"

/* Dispatch-table helper byte offsets. NOT decoration: the arm64 encoder passes
** the .dasc's DISP_* immediates through into the generated dasm_put() calls as
** C identifiers, so vm_arm64_host.h (included below) compiles against these. */
#define DISP_SAFEPOINT      2056
#define DISP_FALLBACK       2064
#define DISP_MESSAGE        2072
#define DISP_REGFILE_GROW   2080
#define DISP_FS_RET         2088
#define DISP_WRITE_BARRIER  2096
#define DISP_GUARD_PUSH     2104
#define DISP_CLASS_ALLOC    2128
#define DISP_STRUCT_ALLOC   2136
#define DISP_CHAN_SEND      2144
#define DISP_CHAN_RECV      2152

/* AUTO-GENERATED — do not edit vm_arm64_host.h directly.
 * Source: dynasm/vm_arm64.dasc  →  cmake --build . --target dynasm_gen
 * CMakeLists.txt copies the fresh build-dir vm_arm64_gen.h here automatically. */
#include "vm_arm64_host.h"

#include <sys/mman.h>
#include <stdio.h>
#if defined(__APPLE__)
#include <pthread.h>
#include <libkern/OSCacheControl.h>
#define TV_JIT_MAP_FLAGS (MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT)
#else
#define TV_JIT_MAP_FLAGS (MAP_PRIVATE | MAP_ANONYMOUS)
#endif

/* Resolve `bl extern NAME` → C function address. For a BL, dasm_encode wants the byte offset from
** the patch site (it shifts >>2 into the rel26). extnames[] is generated from .dasc `bl extern` uses. */
static int tv_dasm_extern(void *ctx, unsigned char *addr, unsigned int idx, int type) {
    void *fn = NULL;
    const char *name = extnames[idx];
    (void)ctx; (void)type;
    /* No externs are currently used by the .dasc; any extern it grows
    ** lands in the abort below until wired here. */
    if (!fn) { fprintf(stderr, "typev: unresolved extern '%s'\n", name); abort(); }
    return (int)((ptrdiff_t)fn - (ptrdiff_t)addr + 4);
}

/* Global label pointers — written by dasm_encode() */
static void* glob_labels[GLOB__MAX];

/* Illegal-access Phase 2: the assembled interpreter's code region, captured at
 * build time. The SIGSEGV classifier converts a null fault to a clean error
 * ONLY when the faulting PC lies in [base, base+size) — i.e. a native
 * interpreter handler, NOT a C helper / plugin (those stay fatal).
 * The region is anonymous rwx (MAP_JIT on Apple), so dladdr is useless — record it. */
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

    /* Allocate executable memory */
    void* code = mmap(NULL, code_size,
                      PROT_READ | PROT_WRITE | PROT_EXEC,
                      TV_JIT_MAP_FLAGS, -1, 0);
    if (code == MAP_FAILED) {
        fprintf(stderr, "typev: mmap for DynASM code failed\n");
        dasm_free(&state);
        return NULL;
    }

    /* Encode into executable memory */
#if defined(__APPLE__)
    pthread_jit_write_protect_np(0);
    rc = dasm_encode(&state, code);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(code, code_size);
#else
    rc = dasm_encode(&state, code);
    __builtin___clear_cache((char*)code, (char*)code + code_size);
#endif
    dasm_free(&state);
    if (rc != 0) {
        fprintf(stderr, "typev: DynASM encode failed: %d\n", rc);
        munmap(code, code_size);
        return NULL;
    }

    tv_dynasm_code_base = code;
    tv_dynasm_code_size = code_size;

    return glob_labels;
}
