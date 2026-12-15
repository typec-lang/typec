#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "../tv_compat.h"
#include "../tv_malloc.h"
#include "../typev.h"
#include "../tvbc.h"
#include "../vm_asm.h"
#include "../tvloader.h"
#include "../tvgc_core.h"
#include "../tv_process.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if (defined(__APPLE__) && defined(__aarch64__)) || \
    (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))) || \
    (defined(_WIN32) && defined(_M_X64))
#define NULL_TRAP_PLATFORM 1
#else
#define NULL_TRAP_PLATFORM 0
#endif

static int hard_null(void) {
#if defined(__SANITIZE_ADDRESS__) || TV_HAS_FEATURE(address_sanitizer)
    return 1;
#else
    const char* hn = getenv("TV_HARD_NULL");
    return hn && hn[0] && strcmp(hn, "0") != 0;
#endif
}

typedef struct {
    tv_core            core;
    tv_gc*             gc;
    tv_regfile         regfile;
    tv_loaded_program* prog;
    tv_process*        owner;
    uint32_t           code_buf[8];
} load_ctx;

static void ctx_init(load_ctx* ctx) {
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));
    ctx->code_buf[0] = make_ad(MOV_RI, 0, 0);
    ctx->code_buf[1] = make_abc(CLASS_GET_I, 1, 0, 0);
    ctx->code_buf[2] = make_ad(FS_RET, 1, 1);

    ctx->prog = calloc(1, sizeof(tv_loaded_program));
    ctx->prog->version = TVBC_VERSION;
    ctx->prog->num_functions = 1;
    ctx->prog->functions = calloc(1, sizeof(tv_loaded_function));
    tv_loaded_function* fn = &ctx->prog->functions[0];
    fn->name_index  = 0xFFFF;
    fn->code_size   = 3;
    fn->num_returns = 1;
    fn->max_reg     = 255;
    fn->framesize   = 256 + 3;
    fn->memory      = ctx->code_buf;
    fn->base        = ctx->code_buf;

    tv_core_init_embedded(&ctx->core, ctx->prog);
    ctx->gc = tv_gc_init();
    ctx->gc->core = &ctx->core;
    ctx->core.gc = ctx->gc;
    tv_regfile_init(&ctx->regfile, 256, 0);
    ctx->core.base = ctx->regfile.regs;
    ctx->core.active_regfile = &ctx->regfile;
    ctx->core.bnt_null_bits_cache = ctx->regfile.null_bits;
    ctx->core.const_base = ctx->code_buf;
    ctx->core.code = ctx->code_buf;
    ctx->core.current_max_reg = 255;
    ctx->core.resume_pc = ctx->code_buf;
    ctx->core.single_step = 0;

    ctx->owner = calloc(1, sizeof(tv_process));
    ctx->core.owner_process = ctx->owner;
}

static void ctx_destroy(load_ctx* ctx) {
    if (ctx->owner->error_msg) TV_FREE(ctx->owner->error_msg);
    free(ctx->owner);
    tv_gc_destroy(ctx->gc);
    tv_regfile_free(&ctx->regfile);
    free(ctx->prog->functions);
    free(ctx->prog);
}

static int check(const char* engine, int rc, load_ctx* ctx) {
    int ok = rc != 0 && ctx->owner->error_code == TV_ERR_NULL_DEREF;
    printf("  %s: %s (rc=%d, error_code=%u)\n", ok ? "PASS" : "FAIL", engine, rc,
           (unsigned)ctx->owner->error_code);
    return ok ? 0 : 1;
}

int main(void) {
    int failed = 0;
    printf("=== null field load: both engines report the null-access code ===\n");
    {
        load_ctx ctx;
        ctx_init(&ctx);
        failed += check("interpreter", tv_core_run(&ctx.core), &ctx);
        ctx_destroy(&ctx);
    }
#if NULL_TRAP_PLATFORM
    if (hard_null()) {
        printf("  SKIP: assembler (hard-null mode: sanitizer build or TV_HARD_NULL)\n");
    } else {
        load_ctx ctx;
        ctx_init(&ctx);
        failed += check("assembler", tv_core_run_asm(&ctx.core), &ctx);
        ctx_destroy(&ctx);
    }
#else
    printf("  SKIP: assembler (no null trap on this platform)\n");
#endif
    printf("=== null field load: %d failed ===\n", failed);
    return failed != 0;
}
