
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../vm_asm.h"
#include "../tvgc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

extern void* tv_asm_struct_alloc(tv_gc* gc, tv_loaded_program* prog, uint32_t shape_id);
extern void* tv_asm_class_alloc(tv_gc* gc, tv_loaded_program* prog, uint32_t shape_id);


#define NUM_TRIALS 200

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static uint64_t rng_state = 0xB0B0CAFE1234DEADULL;

static uint64_t rng64(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}


typedef struct {
    tv_core   c_core;
    tv_core   a_core;
    tv_gc*    c_gc;
    tv_gc*    a_gc;
    tv_regfile c_regfile;
    tv_regfile a_regfile;
    tv_loaded_program* prog;
    uint32_t  code_buf[8];
} dual_ctx;


static void build_bnt_struct_shape(tv_loaded_struct_shape* shape, uint16_t num_fields) {
    shape->num_fields = num_fields;
    shape->data_size  = num_fields * 8;
    shape->fields = calloc(num_fields, sizeof(tv_struct_field_shape));

    for (uint16_t j = 0; j < num_fields; j++) {
        shape->fields[j].type.tag = 0;
    }

    shape->nullbm_bytes = (uint16_t)((shape->num_fields + 7) / 8);
    shape->cached_init_nullbm = calloc(shape->nullbm_bytes, 1);
    for (uint16_t j = 0; j < num_fields; j++) {
        shape->cached_init_nullbm[j / 8] |= (uint8_t)(1u << (j % 8));
    }

    shape->ptrbm_bytes  = (uint16_t)((shape->num_fields + 7) / 8);
    shape->cached_ptrbm = calloc(shape->ptrbm_bytes ? shape->ptrbm_bytes : 1, 1);

    size_t data_off = (sizeof(tv_struct) + 7) & ~(size_t)7;
    size_t total    = data_off + shape->data_size + shape->nullbm_bytes;

    shape->tmpl.total_size  = total;
    shape->tmpl.copy_size   = sizeof(tv_struct);
    shape->tmpl.data_offset = data_off;

    shape->tmpl.image = calloc(1, shape->tmpl.copy_size);
    tv_struct* tmpl_s = (tv_struct*)shape->tmpl.image;

    tmpl_s->header.type = TV_OBJ_STRUCT;
    tmpl_s->header._gc_gray = 0;
    tmpl_s->nfields  = (uint8_t)shape->num_fields;
    tmpl_s->shape_id = 0;
    memset(tmpl_s->ptrbm, 0, sizeof(tmpl_s->ptrbm));
}

static void free_bnt_struct_shape(tv_loaded_struct_shape* shape) {
    free(shape->fields);
    free(shape->cached_ptrbm);
    free(shape->tmpl.image);
    free(shape->cached_init_nullbm);
}

static void build_bnt_class_shape(tv_loaded_class_shape* cls, uint8_t num_fields,
                                   uint16_t num_methods, uint32_t uid) {
    cls->uid = uid;
    cls->num_fields = num_fields;
    cls->num_methods = num_methods;

    cls->fields = calloc(num_fields, sizeof(tv_class_field_shape));
    for (uint8_t j = 0; j < num_fields; j++) {
        cls->fields[j].local_field_id = j;
        cls->fields[j].type.tag = 0;
    }

    cls->methods = calloc(num_methods, sizeof(tv_class_method_entry));
    for (uint16_t j = 0; j < num_methods; j++) {
        cls->methods[j].method_id = j;
        cls->methods[j].func_index = 0;
    }

    cls->method_name_bm_size = (num_methods > 0) ? ((num_methods + 63) / 64) : 0;
    if (cls->method_name_bm_size > 0) {
        cls->method_name_bm = calloc(cls->method_name_bm_size, sizeof(uint64_t));
        for (uint16_t j = 0; j < num_methods; j++) {
            uint16_t word = j / 64;
            uint16_t bit = j % 64;
            cls->method_name_bm[word] |= (1ULL << bit);
        }
    } else {
        cls->method_name_bm = NULL;
    }

    memset(cls->ptr_bitmap, 0, sizeof(cls->ptr_bitmap));

    cls->nullbm_bytes = (num_fields + 7) / 8;
    cls->cached_init_nullbm = calloc(cls->nullbm_bytes, 1);
    for (uint8_t j = 0; j < num_fields; j++) {
        cls->cached_init_nullbm[j / 8] |= (1 << (j % 8));
    }

    size_t gmethods_bytes = (num_methods > 0)
        ? ((size_t)num_methods * sizeof(uint32_t))
        : 0;
    size_t gmethods_off = sizeof(tv_class);
    size_t bm_off = (gmethods_off + gmethods_bytes + 7) & ~(size_t)7;
    size_t bm_bytes = cls->method_name_bm_size * sizeof(uint64_t);
    size_t foffset_off = (bm_off + bm_bytes + 1) & ~(size_t)1;
    size_t foffset_bytes = (size_t)num_fields * sizeof(uint16_t);
    size_t data_off = (foffset_off + foffset_bytes + 7) & ~(size_t)7;
    size_t data_bytes = (size_t)num_fields * 8;
    size_t total = data_off + data_bytes + cls->nullbm_bytes;
    size_t copy_size = data_off;

    cls->tmpl.total_size = total;
    cls->tmpl.copy_size = copy_size;
    cls->tmpl.gmethods_offset = (num_methods > 0) ? gmethods_off : 0;
    cls->tmpl.method_name_bm_offset = (cls->method_name_bm_size > 0) ? bm_off : 0;
    cls->tmpl.foffset_offset = (num_fields > 0) ? foffset_off : 0;
    cls->tmpl.data_offset = (num_fields > 0) ? data_off : 0;

    cls->tmpl.image = calloc(1, copy_size);
    tv_class* tmpl_c = (tv_class*)cls->tmpl.image;
    tmpl_c->header.type = TV_OBJ_CLASS;
    tmpl_c->header._gc_gray = 0;
    tmpl_c->uid = uid;
    tmpl_c->nmethods = num_methods;
    tmpl_c->method_name_bm_size = cls->method_name_bm_size;
    tmpl_c->nfields = num_fields;
    tmpl_c->ptrbm = cls->ptr_bitmap;

    if (num_methods > 0) {
        uint32_t* gm = (uint32_t*)(cls->tmpl.image + gmethods_off);
        for (uint16_t j = 0; j < num_methods; j++)
            gm[j] = cls->methods[j].func_index;
    }

    if (cls->method_name_bm_size > 0) {
        memcpy(cls->tmpl.image + bm_off, cls->method_name_bm,
               cls->method_name_bm_size * sizeof(uint64_t));
    }

    if (num_fields > 0) {
        uint16_t* fo = (uint16_t*)(cls->tmpl.image + foffset_off);
        for (uint8_t j = 0; j < num_fields; j++)
            fo[j] = j * 8;
    }
}

static void free_bnt_class_shape(tv_loaded_class_shape* cls) {
    free(cls->fields);
    free(cls->methods);
    free(cls->method_name_bm);
    free(cls->tmpl.image);
    free(cls->cached_init_nullbm);
}

static void sync_packed_code(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        tv_loaded_function* fn = &prog->functions[i];
        if (!fn->memory) continue;
        memcpy((uint32_t*)fn->base,
               fn->memory + fn->const_pool_slots, (size_t)fn->code_size * 4u);
        if (fn->const_pool_slots)
            memcpy(fn->base - fn->const_pool_slots,
                   fn->memory, (size_t)fn->const_pool_slots * 4u);
    }
}

static void dual_ctx_init(dual_ctx* ctx) {
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));

    ctx->prog = calloc(1, sizeof(tv_loaded_program));
    ctx->prog->version = TVBC_VERSION;
    ctx->prog->has_bnt = 1;
    ctx->prog->num_functions = 1;
    ctx->prog->functions = calloc(1, sizeof(tv_loaded_function));
    tv_loaded_function* fn = &ctx->prog->functions[0];
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = 8;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = 255;
    fn->has_bnt = 1;
    fn->memory = ctx->code_buf;
    fn->base = ctx->code_buf;

    ctx->prog->entry_func_index = 0;
    ctx->prog->num_globals = 0;
    ctx->prog->num_strings = 0;

    ctx->prog->num_structs = 1;
    ctx->prog->struct_shapes = calloc(1, sizeof(tv_loaded_struct_shape));
    build_bnt_struct_shape(&ctx->prog->struct_shapes[0], 4);

    ctx->prog->num_classes = 1;
    ctx->prog->class_shapes = calloc(1, sizeof(tv_loaded_class_shape));
    build_bnt_class_shape(&ctx->prog->class_shapes[0], 4, 2, 99);

    ctx->prog->num_method_slots = 4;
    ctx->prog->num_method_names = 4;

    tv_core_init_embedded(&ctx->c_core, ctx->prog);
    ctx->c_gc = tv_gc_init();
    ctx->c_gc->core = &ctx->c_core;
    ctx->c_core.gc = ctx->c_gc;
    tv_regfile_init(&ctx->c_regfile, 256, 1);
    ctx->c_core.base = ctx->c_regfile.regs;
    ctx->c_core.active_regfile = &ctx->c_regfile;
    ctx->c_core.bnt_null_bits_cache = ctx->c_regfile.null_bits;
    ctx->c_core.const_base = ctx->prog->functions[0].base;
    ctx->c_core.code = ctx->prog->functions[0].base;

    tv_core_init_embedded(&ctx->a_core, ctx->prog);
    ctx->a_gc = tv_gc_init();
    ctx->a_gc->core = &ctx->a_core;
    ctx->a_core.gc = ctx->a_gc;
    tv_regfile_init(&ctx->a_regfile, 256, 1);
    ctx->a_core.base = ctx->a_regfile.regs;
    ctx->a_core.active_regfile = &ctx->a_regfile;
    ctx->a_core.bnt_null_bits_cache = ctx->a_regfile.null_bits;
    ctx->a_core.const_base = ctx->prog->functions[0].base;
    ctx->a_core.code = ctx->prog->functions[0].base;
}

static void dual_ctx_destroy(dual_ctx* ctx) {
    tv_gc_destroy(ctx->c_gc);
    tv_regfile_free(&ctx->c_regfile);
    tv_gc_destroy(ctx->a_gc);
    tv_regfile_free(&ctx->a_regfile);
    for (int i = 0; i < ctx->prog->num_structs; i++)
        free_bnt_struct_shape(&ctx->prog->struct_shapes[i]);
    free(ctx->prog->struct_shapes);
    for (int i = 0; i < ctx->prog->num_classes; i++)
        free_bnt_class_shape(&ctx->prog->class_shapes[i]);
    free(ctx->prog->class_shapes);
    ctx->prog->functions[0].memory = NULL;
    free(ctx->prog->functions);
    free(ctx->prog);
}

static void dual_ctx_reset(dual_ctx* ctx) {
    memset(ctx->c_core.base, 0, 256 * sizeof(tv_reg));
    memset(ctx->a_core.base, 0, 256 * sizeof(tv_reg));
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));
    if (ctx->c_regfile.null_bits)
        memset(ctx->c_regfile.null_bits, 0, TV_NB_WORDS(256) * sizeof(uint64_t));
    if (ctx->a_regfile.null_bits)
        memset(ctx->a_regfile.null_bits, 0, TV_NB_WORDS(256) * sizeof(uint64_t));
}

static int run_c(dual_ctx* ctx) {
    sync_packed_code(ctx->prog);
    ctx->c_core.resume_pc = ctx->prog->functions[0].base;
    ctx->c_core.single_step = 0;
    return tv_core_run(&ctx->c_core);
}

static int run_asm(dual_ctx* ctx) {
    sync_packed_code(ctx->prog);
    ctx->a_core.resume_pc = ctx->prog->functions[0].base;
    return tv_core_run_asm(&ctx->a_core);
}

static int check_reg(const char* test_name, int trial, uint8_t reg,
                     tv_core* c_core, tv_core* a_core) {
    uint64_t c_val = c_core->base[reg].u64;
    uint64_t a_val = a_core->base[reg].u64;
    if (c_val != a_val) {
        fprintf(stderr, "  MISMATCH %s trial %d: R[%u] C=0x%016llx ASM=0x%016llx\n",
                test_name, trial, reg,
                (unsigned long long)c_val, (unsigned long long)a_val);
        return 1;
    }
    return 0;
}

static int check_null_bit(const char* test_name, int trial, uint32_t slot,
                          tv_regfile* c_rf, tv_regfile* a_rf) {
    int c_bit = (c_rf->null_bits && TV_NB_GET(c_rf, slot)) ? 1 : 0;
    int a_bit = (a_rf->null_bits && TV_NB_GET(a_rf, slot)) ? 1 : 0;
    if (c_bit != a_bit) {
        fprintf(stderr, "  MISMATCH %s trial %d: null_bit[%u] C=%d ASM=%d\n",
                test_name, trial, slot, c_bit, a_bit);
        return 1;
    }
    return 0;
}

static int check_struct_nullbm_bit(const char* test_name, int trial,
                                    tv_struct* c_s, tv_struct* a_s, uint8_t field) {
    uint8_t* c_nbm = tv_struct_nullbm(c_s);
    uint8_t* a_nbm = tv_struct_nullbm(a_s);
    int c_bit = (c_nbm[field / 8] & (1 << (field % 8))) ? 1 : 0;
    int a_bit = (a_nbm[field / 8] & (1 << (field % 8))) ? 1 : 0;
    if (c_bit != a_bit) {
        fprintf(stderr, "  MISMATCH %s trial %d: struct_nullbm[%u] C=%d ASM=%d\n",
                test_name, trial, field, c_bit, a_bit);
        return 1;
    }
    return 0;
}

static int check_class_nullbm_bit(const char* test_name, int trial,
                                   tv_class* c_cls, tv_class* a_cls, uint8_t field) {
    uint8_t* c_nbm = tv_class_nullbm(c_cls);
    uint8_t* a_nbm = tv_class_nullbm(a_cls);
    int c_bit = (c_nbm[field / 8] & (1 << (field % 8))) ? 1 : 0;
    int a_bit = (a_nbm[field / 8] & (1 << (field % 8))) ? 1 : 0;
    if (c_bit != a_bit) {
        fprintf(stderr, "  MISMATCH %s trial %d: class_nullbm[%u] C=%d ASM=%d\n",
                test_name, trial, field, c_bit, a_bit);
        return 1;
    }
    return 0;
}

static void test_result(const char* name, int failures) {
    tests_run++;
    if (failures == 0) {
        printf("  PASS: %s\n", name);
        tests_passed++;
    } else {
        fprintf(stderr, "  FAIL: %s (%d failures)\n", name, failures);
        tests_failed++;
    }
}


static tv_struct* alloc_bnt_test_struct(tv_gc* gc, tv_loaded_program* prog,
                                         uint32_t shape_id) {
    tv_struct* s = (tv_struct*)tv_asm_struct_alloc(gc, prog, shape_id);
    if (!s) return NULL;
    for (uint8_t i = 0; i < s->nfields; i++)
        s->data[i] = (uint64_t)(i + 1) * 0x1111111111111111ULL;
    return s;
}

static tv_class* alloc_bnt_test_class(tv_gc* gc, tv_loaded_program* prog,
                                       uint32_t shape_id) {
    tv_class* cls = (tv_class*)tv_asm_class_alloc(gc, prog, shape_id);
    if (!cls) return NULL;
    for (uint8_t i = 0; i < cls->nfields; i++) {
        uint64_t val = (uint64_t)(i + 10) * 0x2222222222222222ULL;
        memcpy(cls->data + cls->foffset[i], &val, 8);
    }
    return cls;
}


static void test_struct_get_n_i(void) {
    const char* name = "STRUCT_GET_NB_I";
    int failures = 0;

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        dual_ctx_reset(&ctx);

        tv_struct* c_s = alloc_bnt_test_struct(ctx.c_gc, ctx.prog, 0);
        tv_struct* a_s = alloc_bnt_test_struct(ctx.a_gc, ctx.prog, 0);
        assert(c_s && a_s);

        uint8_t field_idx = rng64() % 4;
        uint8_t dst = 0, src = 1;

        uint8_t* c_nbm = tv_struct_nullbm(c_s);
        uint8_t* a_nbm = tv_struct_nullbm(a_s);
        c_nbm[field_idx / 8] |= (1 << (field_idx % 8));
        a_nbm[field_idx / 8] |= (1 << (field_idx % 8));

        ctx.code_buf[0] = make_abc(STRUCT_GET_NB_I, dst, src, field_idx);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[src].ptr = (uintptr_t)c_s;
        ctx.a_core.base[src].ptr = (uintptr_t)a_s;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);
        failures += check_null_bit(name, trial, 0 + dst,
                                   &ctx.c_regfile, &ctx.a_regfile);

        if (failures >= 3) break;
    }

    if (failures < 3) {
        for (int trial = 0; trial < NUM_TRIALS; trial++) {
            dual_ctx_reset(&ctx);

            tv_struct* c_s = alloc_bnt_test_struct(ctx.c_gc, ctx.prog, 0);
            tv_struct* a_s = alloc_bnt_test_struct(ctx.a_gc, ctx.prog, 0);
            assert(c_s && a_s);

            uint8_t field_idx = rng64() % 4;
            uint8_t dst = 0, src = 1;

            TV_NB_SET(&ctx.c_regfile, 0 + dst);
            TV_NB_SET(&ctx.a_regfile, 0 + dst);

            ctx.code_buf[0] = make_abc(STRUCT_GET_NB_I, dst, src, field_idx);
            ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

            ctx.c_core.base[src].ptr = (uintptr_t)c_s;
            ctx.a_core.base[src].ptr = (uintptr_t)a_s;

            run_c(&ctx);
            run_asm(&ctx);

            failures += check_reg(name, trial + NUM_TRIALS, dst, &ctx.c_core, &ctx.a_core);
            failures += check_null_bit(name, trial + NUM_TRIALS, 0 + dst,
                                       &ctx.c_regfile, &ctx.a_regfile);

            if (failures >= 3) break;
        }
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_struct_set_n_i(void) {
    const char* name = "STRUCT_SET_NB_I";
    int failures = 0;

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        dual_ctx_reset(&ctx);

        tv_struct* c_s = alloc_bnt_test_struct(ctx.c_gc, ctx.prog, 0);
        tv_struct* a_s = alloc_bnt_test_struct(ctx.a_gc, ctx.prog, 0);
        assert(c_s && a_s);

        uint8_t field_idx = rng64() % 4;
        uint64_t write_val = rng64();
        uint8_t val_reg = 0, struct_reg = 1;

        TV_NB_SET(&ctx.c_regfile, 0 + val_reg);
        TV_NB_SET(&ctx.a_regfile, 0 + val_reg);

        ctx.code_buf[0] = make_abc(STRUCT_SET_NB_I, val_reg, struct_reg, field_idx);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[val_reg].u64 = write_val;
        ctx.c_core.base[struct_reg].ptr = (uintptr_t)c_s;

        ctx.a_core.base[val_reg].u64 = write_val;
        ctx.a_core.base[struct_reg].ptr = (uintptr_t)a_s;

        run_c(&ctx);
        run_asm(&ctx);

        if (c_s->data[field_idx] != a_s->data[field_idx]) {
            fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, field_idx,
                    (unsigned long long)c_s->data[field_idx],
                    (unsigned long long)a_s->data[field_idx]);
            failures++;
        }

        failures += check_struct_nullbm_bit(name, trial, c_s, a_s, field_idx);

        if (failures >= 3) break;
    }

    if (failures < 3) {
        for (int trial = 0; trial < NUM_TRIALS; trial++) {
            dual_ctx_reset(&ctx);

            tv_struct* c_s = alloc_bnt_test_struct(ctx.c_gc, ctx.prog, 0);
            tv_struct* a_s = alloc_bnt_test_struct(ctx.a_gc, ctx.prog, 0);
            assert(c_s && a_s);

            uint8_t field_idx = rng64() % 4;
            uint64_t write_val = rng64();
            uint8_t val_reg = 0, struct_reg = 1;

            uint8_t* c_nbm = tv_struct_nullbm(c_s);
            uint8_t* a_nbm = tv_struct_nullbm(a_s);
            c_nbm[field_idx / 8] |= (1 << (field_idx % 8));
            a_nbm[field_idx / 8] |= (1 << (field_idx % 8));

            ctx.code_buf[0] = make_abc(STRUCT_SET_NB_I, val_reg, struct_reg, field_idx);
            ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

            ctx.c_core.base[val_reg].u64 = write_val;
            ctx.c_core.base[struct_reg].ptr = (uintptr_t)c_s;

            ctx.a_core.base[val_reg].u64 = write_val;
            ctx.a_core.base[struct_reg].ptr = (uintptr_t)a_s;

            run_c(&ctx);
            run_asm(&ctx);

            if (c_s->data[field_idx] != a_s->data[field_idx]) {
                fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                        name, trial + NUM_TRIALS, field_idx,
                        (unsigned long long)c_s->data[field_idx],
                        (unsigned long long)a_s->data[field_idx]);
                failures++;
            }

            failures += check_struct_nullbm_bit(name, trial + NUM_TRIALS, c_s, a_s, field_idx);

            if (failures >= 3) break;
        }
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_class_get_n_i(void) {
    const char* name = "CLASS_GET_NB_I";
    int failures = 0;

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        dual_ctx_reset(&ctx);

        tv_class* c_cls = alloc_bnt_test_class(ctx.c_gc, ctx.prog, 0);
        tv_class* a_cls = alloc_bnt_test_class(ctx.a_gc, ctx.prog, 0);
        assert(c_cls && a_cls);

        uint8_t fid = rng64() % 4;
        uint8_t dst = 0, src = 1;

        uint8_t* c_nbm = tv_class_nullbm(c_cls);
        uint8_t* a_nbm = tv_class_nullbm(a_cls);
        c_nbm[fid / 8] |= (1 << (fid % 8));
        a_nbm[fid / 8] |= (1 << (fid % 8));

        ctx.code_buf[0] = make_abc(CLASS_GET_NB_I, dst, src, fid);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[src].ptr = (uintptr_t)c_cls;
        ctx.a_core.base[src].ptr = (uintptr_t)a_cls;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);
        failures += check_null_bit(name, trial, 0 + dst,
                                   &ctx.c_regfile, &ctx.a_regfile);

        if (failures >= 3) break;
    }

    if (failures < 3) {
        for (int trial = 0; trial < NUM_TRIALS; trial++) {
            dual_ctx_reset(&ctx);

            tv_class* c_cls = alloc_bnt_test_class(ctx.c_gc, ctx.prog, 0);
            tv_class* a_cls = alloc_bnt_test_class(ctx.a_gc, ctx.prog, 0);
            assert(c_cls && a_cls);

            uint8_t fid = rng64() % 4;
            uint8_t dst = 0, src = 1;

            TV_NB_SET(&ctx.c_regfile, 0 + dst);
            TV_NB_SET(&ctx.a_regfile, 0 + dst);

            ctx.code_buf[0] = make_abc(CLASS_GET_NB_I, dst, src, fid);
            ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

            ctx.c_core.base[src].ptr = (uintptr_t)c_cls;
            ctx.a_core.base[src].ptr = (uintptr_t)a_cls;

            run_c(&ctx);
            run_asm(&ctx);

            failures += check_reg(name, trial + NUM_TRIALS, dst, &ctx.c_core, &ctx.a_core);
            failures += check_null_bit(name, trial + NUM_TRIALS, 0 + dst,
                                       &ctx.c_regfile, &ctx.a_regfile);

            if (failures >= 3) break;
        }
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_class_set_n_i(void) {
    const char* name = "CLASS_SET_NB_I";
    int failures = 0;

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        dual_ctx_reset(&ctx);

        tv_class* c_cls = alloc_bnt_test_class(ctx.c_gc, ctx.prog, 0);
        tv_class* a_cls = alloc_bnt_test_class(ctx.a_gc, ctx.prog, 0);
        assert(c_cls && a_cls);

        uint8_t fid = rng64() % 4;
        uint64_t write_val = rng64();
        uint8_t val_reg = 0, cls_reg = 1;

        TV_NB_SET(&ctx.c_regfile, 0 + val_reg);
        TV_NB_SET(&ctx.a_regfile, 0 + val_reg);

        ctx.code_buf[0] = make_abc(CLASS_SET_NB_I, val_reg, cls_reg, fid);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[val_reg].u64 = write_val;
        ctx.c_core.base[cls_reg].ptr = (uintptr_t)c_cls;

        ctx.a_core.base[val_reg].u64 = write_val;
        ctx.a_core.base[cls_reg].ptr = (uintptr_t)a_cls;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_field_val, a_field_val;
        memcpy(&c_field_val, c_cls->data + c_cls->foffset[fid], 8);
        memcpy(&a_field_val, a_cls->data + a_cls->foffset[fid], 8);
        if (c_field_val != a_field_val) {
            fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, fid,
                    (unsigned long long)c_field_val,
                    (unsigned long long)a_field_val);
            failures++;
        }

        failures += check_class_nullbm_bit(name, trial, c_cls, a_cls, fid);

        if (failures >= 3) break;
    }

    if (failures < 3) {
        for (int trial = 0; trial < NUM_TRIALS; trial++) {
            dual_ctx_reset(&ctx);

            tv_class* c_cls = alloc_bnt_test_class(ctx.c_gc, ctx.prog, 0);
            tv_class* a_cls = alloc_bnt_test_class(ctx.a_gc, ctx.prog, 0);
            assert(c_cls && a_cls);

            uint8_t fid = rng64() % 4;
            uint64_t write_val = rng64();
            uint8_t val_reg = 0, cls_reg = 1;

            uint8_t* c_nbm = tv_class_nullbm(c_cls);
            uint8_t* a_nbm = tv_class_nullbm(a_cls);
            c_nbm[fid / 8] |= (1 << (fid % 8));
            a_nbm[fid / 8] |= (1 << (fid % 8));

            ctx.code_buf[0] = make_abc(CLASS_SET_NB_I, val_reg, cls_reg, fid);
            ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

            ctx.c_core.base[val_reg].u64 = write_val;
            ctx.c_core.base[cls_reg].ptr = (uintptr_t)c_cls;

            ctx.a_core.base[val_reg].u64 = write_val;
            ctx.a_core.base[cls_reg].ptr = (uintptr_t)a_cls;

            run_c(&ctx);
            run_asm(&ctx);

            uint64_t c_field_val, a_field_val;
            memcpy(&c_field_val, c_cls->data + c_cls->foffset[fid], 8);
            memcpy(&a_field_val, a_cls->data + a_cls->foffset[fid], 8);
            if (c_field_val != a_field_val) {
                fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                        name, trial + NUM_TRIALS, fid,
                        (unsigned long long)c_field_val,
                        (unsigned long long)a_field_val);
                failures++;
            }

            failures += check_class_nullbm_bit(name, trial + NUM_TRIALS, c_cls, a_cls, fid);

            if (failures >= 3) break;
        }
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_struct_set_n_nn_i(void) {
    const char* name = "STRUCT_SET_NB_NN_I (Phase 9 fused)";
    int failures = 0;

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        dual_ctx_reset(&ctx);

        tv_struct* c_s = alloc_bnt_test_struct(ctx.c_gc, ctx.prog, 0);
        tv_struct* a_s = alloc_bnt_test_struct(ctx.a_gc, ctx.prog, 0);
        assert(c_s && a_s);

        uint8_t field_idx = rng64() % 4;
        uint64_t write_val = rng64();
        uint8_t val_reg = 0, struct_reg = 1;

        uint8_t* c_nbm = tv_struct_nullbm(c_s);
        uint8_t* a_nbm = tv_struct_nullbm(a_s);
        c_nbm[field_idx / 8] |= (1 << (field_idx % 8));
        a_nbm[field_idx / 8] |= (1 << (field_idx % 8));
        TV_NB_SET(&ctx.c_regfile, 0 + val_reg);
        TV_NB_SET(&ctx.a_regfile, 0 + val_reg);

        ctx.code_buf[0] = make_abc(STRUCT_SET_NB_NN_I, val_reg, struct_reg, field_idx);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[val_reg].u64 = write_val;
        ctx.c_core.base[struct_reg].ptr = (uintptr_t)c_s;
        ctx.a_core.base[val_reg].u64 = write_val;
        ctx.a_core.base[struct_reg].ptr = (uintptr_t)a_s;

        run_c(&ctx);
        run_asm(&ctx);

        if (c_s->data[field_idx] != a_s->data[field_idx]) {
            fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, field_idx,
                    (unsigned long long)c_s->data[field_idx],
                    (unsigned long long)a_s->data[field_idx]);
            failures++;
        }
        if (c_s->data[field_idx] != write_val) {
            fprintf(stderr, "  MISMATCH %s trial %d: data not stored (C=0x%016llx, expect 0x%016llx)\n",
                    name, trial, (unsigned long long)c_s->data[field_idx],
                    (unsigned long long)write_val);
            failures++;
        }
        int c_bit = (c_nbm[field_idx / 8] & (1 << (field_idx % 8))) ? 1 : 0;
        int a_bit = (a_nbm[field_idx / 8] & (1 << (field_idx % 8))) ? 1 : 0;
        if (c_bit != 0 || a_bit != 0) {
            fprintf(stderr, "  MISMATCH %s trial %d: nullbm bit not cleared (C=%d ASM=%d)\n",
                    name, trial, c_bit, a_bit);
            failures++;
        }

        if (failures >= 3) break;
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_class_set_n_nn_i(void) {
    const char* name = "CLASS_SET_NB_NN_I (Phase 9 fused)";
    int failures = 0;

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        dual_ctx_reset(&ctx);

        tv_class* c_cls = alloc_bnt_test_class(ctx.c_gc, ctx.prog, 0);
        tv_class* a_cls = alloc_bnt_test_class(ctx.a_gc, ctx.prog, 0);
        assert(c_cls && a_cls);

        uint8_t fid = rng64() % 4;
        uint64_t write_val = rng64();
        uint8_t val_reg = 0, cls_reg = 1;

        uint8_t* c_nbm = tv_class_nullbm(c_cls);
        uint8_t* a_nbm = tv_class_nullbm(a_cls);
        c_nbm[fid / 8] |= (1 << (fid % 8));
        a_nbm[fid / 8] |= (1 << (fid % 8));
        TV_NB_SET(&ctx.c_regfile, 0 + val_reg);
        TV_NB_SET(&ctx.a_regfile, 0 + val_reg);

        ctx.code_buf[0] = make_abc(CLASS_SET_NB_NN_I, val_reg, cls_reg, fid);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[val_reg].u64 = write_val;
        ctx.c_core.base[cls_reg].ptr = (uintptr_t)c_cls;
        ctx.a_core.base[val_reg].u64 = write_val;
        ctx.a_core.base[cls_reg].ptr = (uintptr_t)a_cls;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_field, a_field;
        memcpy(&c_field, c_cls->data + c_cls->foffset[fid], 8);
        memcpy(&a_field, a_cls->data + a_cls->foffset[fid], 8);
        if (c_field != a_field) {
            fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, fid,
                    (unsigned long long)c_field, (unsigned long long)a_field);
            failures++;
        }
        if (c_field != write_val) {
            fprintf(stderr, "  MISMATCH %s trial %d: data not stored\n", name, trial);
            failures++;
        }
        int c_bit = (c_nbm[fid / 8] & (1 << (fid % 8))) ? 1 : 0;
        int a_bit = (a_nbm[fid / 8] & (1 << (fid % 8))) ? 1 : 0;
        if (c_bit != 0 || a_bit != 0) {
            fprintf(stderr, "  MISMATCH %s trial %d: nullbm bit not cleared (C=%d ASM=%d)\n",
                    name, trial, c_bit, a_bit);
            failures++;
        }

        if (failures >= 3) break;
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void canary_absolute(void) {
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    ctx.c_core.base[1].u64 = 40; ctx.c_core.base[2].u64 = 2;
    ctx.a_core.base[1].u64 = 40; ctx.a_core.base[2].u64 = 2;
    ctx.code_buf[0] = make_abc(ADD_IU_RR, 7, 1, 2);
    ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);
    run_c(&ctx); run_asm(&ctx);
    if (ctx.c_core.base[7].u64 != 42 || ctx.a_core.base[7].u64 != 42) {
        fprintf(stderr, "CANARY FAILED: post-init mutation not executed "
                "(C=%llu ASM=%llu, want 42) -- all parity below would be vacuous\n",
                (unsigned long long)ctx.c_core.base[7].u64,
                (unsigned long long)ctx.a_core.base[7].u64);
        exit(1);
    }
    dual_ctx_destroy(&ctx);
    printf("canary: post-init mutation reaches execution on both engines\n");
}

int main(void) {
    printf("=== ASM BNT Struct/Class Parity Test ===\n");
    printf("Testing BNT struct/class opcodes x %d trials each\n\n", NUM_TRIALS);

    tv_asm_dispatch_init();

    canary_absolute();

    printf("--- BNT struct ops ---\n");
    test_struct_get_n_i();
    test_struct_set_n_i();
    test_struct_set_n_nn_i();

    printf("--- BNT class ops ---\n");
    test_class_get_n_i();
    test_class_set_n_i();
    test_class_set_n_nn_i();

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);

    return tests_failed > 0 ? 1 : 0;
}
