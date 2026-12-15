
#include "../typev.h"
#include "../tvbc.h"
#include "../vm_asm.h"
#include "../tvloader.h"
#include "../tvgc_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

extern void* tv_asm_struct_alloc(tv_gc* gc, tv_loaded_program* prog, uint32_t shape_id);
extern void* tv_asm_class_alloc(tv_gc* gc, tv_loaded_program* prog, uint32_t shape_id);
extern void* tv_asm_arr_alloc(tv_gc* gc, uint64_t len, uint8_t c);


#define NUM_TRIALS 200

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static uint64_t rng_state = 0xCAFEBABEDEAD1234ULL;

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

static void dual_ctx_init(dual_ctx* ctx, tv_loaded_program* prog) {
    ctx->prog = prog;
    tv_core_init_embedded(&ctx->c_core, prog);
    uint32_t* code = prog->functions[0].base;
    ctx->c_gc = tv_gc_init();
    ctx->c_gc->core = &ctx->c_core;
    ctx->c_core.gc = ctx->c_gc;
    tv_regfile_init(&ctx->c_regfile, 256, 0);
    ctx->c_core.base = ctx->c_regfile.regs;
    ctx->c_core.active_regfile = &ctx->c_regfile;
    ctx->c_core.bnt_null_bits_cache = ctx->c_regfile.null_bits;
    ctx->c_core.const_base = code;
    ctx->c_core.code = code;

    tv_core_init_embedded(&ctx->a_core, prog);
    ctx->a_gc = tv_gc_init();
    ctx->a_gc->core = &ctx->a_core;
    ctx->a_core.gc = ctx->a_gc;
    tv_regfile_init(&ctx->a_regfile, 256, 0);
    ctx->a_core.base = ctx->a_regfile.regs;
    ctx->a_core.active_regfile = &ctx->a_regfile;
    ctx->a_core.bnt_null_bits_cache = ctx->a_regfile.null_bits;
    ctx->a_core.const_base = code;
    ctx->a_core.code = code;
}

static void dual_ctx_destroy(dual_ctx* ctx) {
    tv_gc_destroy(ctx->c_gc);
    tv_regfile_free(&ctx->c_regfile);
    tv_gc_destroy(ctx->a_gc);
    tv_regfile_free(&ctx->a_regfile);
}

static void dual_ctx_reset_regs(dual_ctx* ctx) {
    memset(ctx->c_core.base, 0, 256 * sizeof(tv_reg));
    memset(ctx->a_core.base, 0, 256 * sizeof(tv_reg));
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


static void build_struct_shape(tv_loaded_struct_shape* shape, uint16_t num_fields,
                                int has_ptr_fields) {
    shape->num_fields = num_fields;
    shape->data_size  = num_fields * 8;
    shape->fields = calloc(num_fields, sizeof(tv_struct_field_shape));

    for (uint16_t j = 0; j < num_fields; j++) {
        shape->fields[j].type.tag = (has_ptr_fields && (j % 2 == 1)) ? TV_TAG_PTR : 0;
    }

    shape->ptrbm_bytes  = (uint16_t)((shape->num_fields + 7) / 8);
    shape->cached_ptrbm = calloc(shape->ptrbm_bytes ? shape->ptrbm_bytes : 1, 1);
    for (uint16_t j = 0; j < num_fields; j++) {
        if (shape->fields[j].type.tag == TV_TAG_PTR)
            shape->cached_ptrbm[j / 8] |= (uint8_t)(1u << (j % 8));
    }

    size_t data_off = (sizeof(tv_struct) + 7) & ~(size_t)7;
    size_t total    = data_off + shape->data_size;

    shape->tmpl.total_size  = total;
    shape->tmpl.copy_size   = sizeof(tv_struct);
    shape->tmpl.data_offset = data_off;

    shape->tmpl.image = calloc(1, shape->tmpl.copy_size);
    tv_struct* tmpl_s = (tv_struct*)shape->tmpl.image;

    int has_ptr = 0;
    for (uint16_t k = 0; k < shape->ptrbm_bytes; k++) {
        if (shape->cached_ptrbm[k]) { has_ptr = 1; break; }
    }
    tmpl_s->header.type = TV_OBJ_STRUCT + has_ptr;
    tmpl_s->header._gc_gray = 0;
    tmpl_s->nfields  = (uint8_t)shape->num_fields;
    tmpl_s->shape_id = 0;
    memset(tmpl_s->ptrbm, 0, sizeof(tmpl_s->ptrbm));
    size_t cb = shape->ptrbm_bytes < sizeof(tmpl_s->ptrbm)
        ? shape->ptrbm_bytes : sizeof(tmpl_s->ptrbm);
    if (shape->cached_ptrbm && cb > 0) memcpy(tmpl_s->ptrbm, shape->cached_ptrbm, cb);
}

static void free_struct_shape(tv_loaded_struct_shape* shape) {
    free(shape->fields);
    free(shape->cached_ptrbm);
    free(shape->tmpl.image);
}

static void build_class_shape(tv_loaded_class_shape* cls, uint8_t num_fields,
                               uint16_t num_methods, uint32_t uid) {
    cls->uid = uid;
    cls->num_fields = num_fields;
    cls->num_methods = num_methods;

    cls->fields = calloc(num_fields, sizeof(tv_class_field_shape));
    for (uint8_t j = 0; j < num_fields; j++) {
        cls->fields[j].local_field_id = j;
        cls->fields[j].type.tag = (j % 2 == 1) ? TV_TAG_PTR : 0;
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
    for (uint8_t j = 0; j < num_fields; j++)
        if (cls->fields[j].type.tag == TV_TAG_PTR)
            cls->ptr_bitmap[j / 64] |= (uint64_t)1 << (j % 64);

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
    size_t total = data_off + data_bytes;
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

static void free_class_shape(tv_loaded_class_shape* cls) {
    free(cls->fields);
    free(cls->methods);
    free(cls->method_name_bm);
    free(cls->tmpl.image);
}

static tv_loaded_program* create_structured_program(uint32_t* code_buf,
                                                      uint32_t code_count) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    prog->version = TVBC_VERSION;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    tv_loaded_function* fn = &prog->functions[0];
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = code_count;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = 255;
    fn->memory = code_buf;
    fn->base = code_buf;

    prog->entry_func_index = 0;
    prog->num_globals = 0;
    prog->num_strings = 0;

    prog->num_structs = 2;
    prog->struct_shapes = calloc(2, sizeof(tv_loaded_struct_shape));
    build_struct_shape(&prog->struct_shapes[0], 4, 0);
    build_struct_shape(&prog->struct_shapes[1], 8, 1);

    prog->num_classes = 1;
    prog->class_shapes = calloc(1, sizeof(tv_loaded_class_shape));
    build_class_shape(&prog->class_shapes[0], 4, 3, 42);

    prog->num_method_slots = 4;
    prog->num_method_names = 4;

    return prog;
}

static void free_structured_program(tv_loaded_program* prog) {
    for (int i = 0; i < prog->num_structs; i++)
        free_struct_shape(&prog->struct_shapes[i]);
    free(prog->struct_shapes);
    for (int i = 0; i < prog->num_classes; i++)
        free_class_shape(&prog->class_shapes[i]);
    free(prog->class_shapes);
    prog->functions[0].memory = NULL;
    free(prog->functions);
    free(prog);
}


static tv_struct* alloc_test_struct(tv_gc* gc, tv_loaded_program* prog,
                                     uint32_t shape_id) {
    tv_struct* s = (tv_struct*)tv_asm_struct_alloc(gc, prog, shape_id);
    if (!s) return NULL;
    for (uint8_t i = 0; i < s->nfields; i++)
        s->data[i] = (uint64_t)(i + 1) * 0x1111111111111111ULL;
    return s;
}

static tv_class* alloc_test_class(tv_gc* gc, tv_loaded_program* prog,
                                    uint32_t shape_id) {
    tv_class* cls = (tv_class*)tv_asm_class_alloc(gc, prog, shape_id);
    if (!cls) return NULL;
    for (uint8_t i = 0; i < cls->nfields; i++) {
        uint64_t val = (uint64_t)(i + 10) * 0x2222222222222222ULL;
        memcpy(cls->data + cls->foffset[i], &val, 8);
    }
    return cls;
}

static tv_array* alloc_test_array(tv_gc* gc, uint64_t len, uint8_t esize,
                                    uint8_t isptr) {
    uint8_t c = (esize << 1) | isptr;
    tv_array* arr = (tv_array*)tv_asm_arr_alloc(gc, len, c);
    if (!arr) return NULL;
    for (uint64_t i = 0; i < len; i++) {
        uint64_t val = (i + 1) * 0x0101010101010101ULL;
        switch (esize) {
            case 1: arr->data[i] = (uint8_t)(val & 0xFF); break;
            case 2: { uint16_t v = (uint16_t)(val & 0xFFFF);
                      memcpy(arr->data + i * 2, &v, 2); } break;
            case 4: { uint32_t v = (uint32_t)(val & 0xFFFFFFFF);
                      memcpy(arr->data + i * 4, &v, 4); } break;
            case 8: memcpy(arr->data + i * 8, &val, 8); break;
        }
    }
    return arr;
}


static void test_struct_get_i(void) {
    const char* name = "STRUCT_GET_I";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_struct* c_s = alloc_test_struct(ctx.c_gc, prog, 0);
        tv_struct* a_s = alloc_test_struct(ctx.a_gc, prog, 0);
        assert(c_s && a_s);

        uint8_t field_idx = rng64() % 4;

        uint8_t dst = 0, src = 1;
        code_buf[0] = make_abc(STRUCT_GET_I, dst, src, field_idx);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[src].ptr = (uintptr_t)c_s;
        ctx.a_core.base[src].ptr = (uintptr_t)a_s;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_struct_get_r(void) {
    const char* name = "STRUCT_GET_R";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_struct* c_s = alloc_test_struct(ctx.c_gc, prog, 0);
        tv_struct* a_s = alloc_test_struct(ctx.a_gc, prog, 0);
        assert(c_s && a_s);

        uint8_t field_idx = rng64() % 4;
        uint8_t dst = 0, src = 1, slot_reg = 2;

        code_buf[0] = make_abc(STRUCT_GET_R, dst, src, slot_reg);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[src].ptr = (uintptr_t)c_s;
        ctx.c_core.base[slot_reg].u64 = field_idx;

        ctx.a_core.base[src].ptr = (uintptr_t)a_s;
        ctx.a_core.base[slot_reg].u64 = field_idx;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}


static void test_struct_set_i(void) {
    const char* name = "STRUCT_SET_I";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_struct* c_s = alloc_test_struct(ctx.c_gc, prog, 0);
        tv_struct* a_s = alloc_test_struct(ctx.a_gc, prog, 0);
        assert(c_s && a_s);

        uint8_t field_idx = rng64() % 4;
        uint64_t write_val = rng64();
        uint8_t val_reg = 0, struct_reg = 1;

        code_buf[0] = make_abc(STRUCT_SET_I, val_reg, struct_reg, field_idx);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[val_reg].u64 = write_val;
        ctx.c_core.base[struct_reg].ptr = (uintptr_t)c_s;

        ctx.a_core.base[val_reg].u64 = write_val;
        ctx.a_core.base[struct_reg].ptr = (uintptr_t)a_s;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_field_val = c_s->data[field_idx];
        uint64_t a_field_val = a_s->data[field_idx];
        if (c_field_val != a_field_val) {
            fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, field_idx,
                    (unsigned long long)c_field_val,
                    (unsigned long long)a_field_val);
            failures++;
        }

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_struct_set_r(void) {
    const char* name = "STRUCT_SET_R";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_struct* c_s = alloc_test_struct(ctx.c_gc, prog, 0);
        tv_struct* a_s = alloc_test_struct(ctx.a_gc, prog, 0);
        assert(c_s && a_s);

        uint8_t field_idx = rng64() % 4;
        uint64_t write_val = rng64();
        uint8_t val_reg = 0, struct_reg = 1, slot_reg = 2;

        code_buf[0] = make_abc(STRUCT_SET_R, val_reg, struct_reg, slot_reg);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[val_reg].u64 = write_val;
        ctx.c_core.base[struct_reg].ptr = (uintptr_t)c_s;
        ctx.c_core.base[slot_reg].u64 = field_idx;

        ctx.a_core.base[val_reg].u64 = write_val;
        ctx.a_core.base[struct_reg].ptr = (uintptr_t)a_s;
        ctx.a_core.base[slot_reg].u64 = field_idx;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_field_val = c_s->data[field_idx];
        uint64_t a_field_val = a_s->data[field_idx];
        if (c_field_val != a_field_val) {
            fprintf(stderr, "  MISMATCH %s trial %d: field[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, field_idx,
                    (unsigned long long)c_field_val,
                    (unsigned long long)a_field_val);
            failures++;
        }

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}


static void test_class_get_i(void) {
    const char* name = "CLASS_GET_I";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_class* c_cls = alloc_test_class(ctx.c_gc, prog, 0);
        tv_class* a_cls = alloc_test_class(ctx.a_gc, prog, 0);
        assert(c_cls && a_cls);

        uint8_t fid = rng64() % 4;
        uint8_t dst = 0, src = 1;

        code_buf[0] = make_abc(CLASS_GET_I, dst, src, fid);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[src].ptr = (uintptr_t)c_cls;
        ctx.a_core.base[src].ptr = (uintptr_t)a_cls;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_class_get_r(void) {
    const char* name = "CLASS_GET_R";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_class* c_cls = alloc_test_class(ctx.c_gc, prog, 0);
        tv_class* a_cls = alloc_test_class(ctx.a_gc, prog, 0);
        assert(c_cls && a_cls);

        uint8_t fid = rng64() % 4;
        uint8_t dst = 0, src = 1, fid_reg = 2;

        code_buf[0] = make_abc(CLASS_GET_R, dst, src, fid_reg);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[src].ptr = (uintptr_t)c_cls;
        ctx.c_core.base[fid_reg].u64 = fid;

        ctx.a_core.base[src].ptr = (uintptr_t)a_cls;
        ctx.a_core.base[fid_reg].u64 = fid;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_class_set_i(void) {
    const char* name = "CLASS_SET_I";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_class* c_cls = alloc_test_class(ctx.c_gc, prog, 0);
        tv_class* a_cls = alloc_test_class(ctx.a_gc, prog, 0);
        assert(c_cls && a_cls);

        uint8_t fid = rng64() % 4;
        uint64_t write_val = rng64();
        uint8_t val_reg = 0, cls_reg = 1;

        code_buf[0] = make_abc(CLASS_SET_I, val_reg, cls_reg, fid);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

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

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_class_set_barrier_parity(int by_reg) {
    const char* name = by_reg ? "CLASS_SET_R barrier" : "CLASS_SET_I barrier";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        tv_class* c_cls = alloc_test_class(ctx.c_gc, prog, 0);
        tv_class* a_cls = alloc_test_class(ctx.a_gc, prog, 0);
        assert(c_cls && a_cls);

        uint8_t fid = (uint8_t)((trial & 1) ? 1 + 2 * (rng64() % 2) : 2 * (rng64() % 2));
        int expect_fire = (fid % 2 == 1);

        tvgc_clear_gray(c_cls);
        tvgc_clear_gray(a_cls);
        ctx.c_gc->ssb_top = 0;
        ctx.a_gc->ssb_top = 0;

        uint8_t val_reg = 0, cls_reg = 1, fid_reg = 2;
        if (by_reg) {
            code_buf[0] = make_abc(CLASS_SET_R, val_reg, cls_reg, fid_reg);
            ctx.c_core.base[fid_reg].u64 = fid;
            ctx.a_core.base[fid_reg].u64 = fid;
        } else {
            code_buf[0] = make_abc(CLASS_SET_I, val_reg, cls_reg, fid);
        }
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[val_reg].u64 = 0;
        ctx.c_core.base[cls_reg].ptr = (uintptr_t)c_cls;
        ctx.a_core.base[val_reg].u64 = 0;
        ctx.a_core.base[cls_reg].ptr = (uintptr_t)a_cls;

        run_c(&ctx);
        run_asm(&ctx);

        int c_fired = tvgc_is_gray(c_cls) && ctx.c_gc->ssb_top == 1 && ctx.c_gc->ssb[0] == (void*)c_cls;
        int a_fired = tvgc_is_gray(a_cls) && ctx.a_gc->ssb_top == 1 && ctx.a_gc->ssb[0] == (void*)a_cls;

        if (c_fired != expect_fire) {
            fprintf(stderr, "  C ENGINE WRONG %s trial %d: field[%u] ptr=%d fired=%d\n",
                    name, trial, fid, expect_fire, c_fired);
            failures++;
        }
        if (a_fired != c_fired) {
            fprintf(stderr, "  MISMATCH %s trial %d: field[%u] ptr=%d  C fired=%d (gray=%d ssb_top=%u)  ASM fired=%d (gray=%d ssb_top=%u)\n",
                    name, trial, fid, expect_fire,
                    c_fired, tvgc_is_gray(c_cls), ctx.c_gc->ssb_top,
                    a_fired, tvgc_is_gray(a_cls), ctx.a_gc->ssb_top);
            failures++;
        }

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}



static void test_array_push_parity(uint8_t esize, uint8_t isptr, int full) {
    char name[80];
    snprintf(name, sizeof(name), "ARRAY_PUSH (esize=%u%s%s)", esize, isptr ? ", pointers" : "", full ? ", full" : "");
    int failures = 0;
    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);
        uint64_t cap = 8, len = full ? cap : rng64() % cap;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, cap, esize, isptr);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, cap, esize, isptr);
        assert(c_arr && a_arr && c_arr->cap >= cap && a_arr->cap >= cap);
        if (!full) { c_arr->len = len; a_arr->len = len; }
        else { len = c_arr->cap; c_arr->len = len; a_arr->len = a_arr->cap; }
        tvgc_clear_gray(c_arr);
        tvgc_clear_gray(a_arr);
        ctx.c_gc->ssb_top = 0;
        ctx.a_gc->ssb_top = 0;
        uint8_t arr_reg = 1, val_reg = 2;
        uint64_t val = isptr ? 0 : rng64();
        code_buf[0] = make_abc(ARRAY_PUSH, arr_reg, val_reg, 0);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);
        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr; ctx.c_core.base[val_reg].u64 = val;
        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr; ctx.a_core.base[val_reg].u64 = val;
        run_c(&ctx);
        run_asm(&ctx);
        uint64_t c_elem = 0, a_elem = 0, want = 0;
        memcpy(&want, &val, esize);
        if (c_arr->len == len + 1) memcpy(&c_elem, c_arr->data + len * esize, esize);
        if (a_arr->len == len + 1) memcpy(&a_elem, a_arr->data + len * esize, esize);
        int same_before = len == 0 || !memcmp(c_arr->data, a_arr->data, (size_t)(len * esize));
        int c_fired = tvgc_is_gray(c_arr), a_fired = tvgc_is_gray(a_arr);
        if (c_arr->len != len + 1 || a_arr->len != len + 1 || c_elem != want || a_elem != want || !same_before ||
            c_fired != a_fired || ctx.c_gc->ssb_top != ctx.a_gc->ssb_top) {
            fprintf(stderr, "  MISMATCH %s trial %d: len=%llu  C len=%llu elem=0x%llx gray=%d ssb=%u  ASM len=%llu elem=0x%llx gray=%d ssb=%u\n",
                    name, trial, (unsigned long long)len,
                    (unsigned long long)c_arr->len, (unsigned long long)c_elem, c_fired, ctx.c_gc->ssb_top,
                    (unsigned long long)a_arr->len, (unsigned long long)a_elem, a_fired, ctx.a_gc->ssb_top);
            failures++;
        }
        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_array_set_ptr_barrier_parity(int by_reg) {
    const char* name = by_reg ? "ARRAY_SET_PTR_RR barrier" : "ARRAY_SET_PTR_RI barrier";
    int failures = 0;
    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);
        tv_array* c_arr = alloc_test_array(ctx.c_gc, 8, 8, 1);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, 8, 8, 1);
        assert(c_arr && a_arr);
        tvgc_clear_gray(c_arr);
        tvgc_clear_gray(a_arr);
        ctx.c_gc->ssb_top = 0;
        ctx.a_gc->ssb_top = 0;
        uint8_t val_reg = 0, arr_reg = 1, idx_reg = 2;
        uint8_t idx = (uint8_t)(rng64() % 8);
        if (by_reg) {
            code_buf[0] = make_abc(ARRAY_SET_PTR_RR, arr_reg, idx_reg, val_reg);
            ctx.c_core.base[idx_reg].u64 = idx;
            ctx.a_core.base[idx_reg].u64 = idx;
        } else {
            code_buf[0] = make_abc(ARRAY_SET_PTR_RI, arr_reg, idx, val_reg);
        }
        code_buf[1] = make_abc(EXIT, 0, 0, 0);
        ctx.c_core.base[val_reg].u64 = 0;
        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;
        ctx.a_core.base[val_reg].u64 = 0;
        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;
        run_c(&ctx);
        run_asm(&ctx);
        int c_fired = tvgc_is_gray(c_arr) && ctx.c_gc->ssb_top == 1 && ctx.c_gc->ssb[0] == (void*)c_arr;
        int a_fired = tvgc_is_gray(a_arr) && ctx.a_gc->ssb_top == 1 && ctx.a_gc->ssb[0] == (void*)a_arr;
        if (!c_fired || !a_fired) {
            fprintf(stderr, "  MISMATCH %s trial %d: idx=%u  C fired=%d (gray=%d ssb_top=%u)  ASM fired=%d (gray=%d ssb_top=%u)\n",
                    name, trial, idx, c_fired, tvgc_is_gray(c_arr), ctx.c_gc->ssb_top, a_fired, tvgc_is_gray(a_arr), ctx.a_gc->ssb_top);
            failures++;
        }
        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}
#include "../tvobj.h"
#define SCK_POOL 4
static void test_str_cat_k_parity(int variant) {
    static const char* names[5] = { "STR_CAT_S_K", "STR_CAT_I_K", "STR_CAT_U_K", "STR_CAT_F_K", "STR_CAT_D_K" };
    int failures = 0;
    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[SCK_POOL + 8] = {0};
        uint32_t* code = code_buf + SCK_POOL;
        tv_loaded_program* prog = create_structured_program(code, 8);
        prog->functions[0].memory = code_buf;
        prog->functions[0].const_pool_slots = SCK_POOL;
        tv_loaded_string* lit = (tv_loaded_string*)calloc(1, sizeof *lit);
        lit->length = 3; lit->data = strdup("abc");
        prog->strings = lit; prog->num_strings = 1;
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);
        ctx.c_core.const_base = TV_FN_KBASE(prog, &prog->functions[0]);
        ctx.a_core.const_base = TV_FN_KBASE(prog, &prog->functions[0]);
        const uint8_t lhs = 0, k = 1, dref = 2, dk = 3;
        uint64_t bits = 0;
        int ref_op, k_op, load_op;
        switch (variant) {
            case 0: ref_op = STR_CAT_S_R; k_op = STR_CAT_S_K; load_op = STR_ALLOC;  bits = 0; break;
            case 1: ref_op = STR_CAT_I_R; k_op = STR_CAT_I_K; load_op = MOV_RK_64;  bits = (uint64_t)(int64_t)(int32_t)(uint32_t)rng64(); break;
            case 2: ref_op = STR_CAT_U_R; k_op = STR_CAT_U_K; load_op = MOV_RK_64;  bits = (uint64_t)(uint32_t)rng64(); break;
            case 3: { ref_op = STR_CAT_F_R; k_op = STR_CAT_F_K; load_op = MOV_RK_32; float fv = (float)(int32_t)(uint32_t)rng64() / 8.0f; uint32_t b; memcpy(&b, &fv, 4); bits = b; break; }
            default: { ref_op = STR_CAT_D_R; k_op = STR_CAT_D_K; load_op = MOV_RK_64; double dv = (double)(int64_t)rng64() / 16.0; memcpy(&bits, &dv, 8); break; }
        }
        code_buf[SCK_POOL - 1] = (uint32_t)bits;
        code_buf[SCK_POOL - 2] = (uint32_t)(bits >> 32);
        code[0] = make_ad(load_op, k, 1);
        code[1] = make_abc(ref_op, dref, lhs, k);
        code[2] = make_abc(k_op, dk, lhs, 1);
        code[3] = make_abc(EXIT, 0, 0, 0);
        tv_string* c_lhs = tv_string_new_copy(&ctx.c_core, "x", 1);
        tv_string* a_lhs = tv_string_new_copy(&ctx.a_core, "x", 1);
        assert(c_lhs && a_lhs);
        ctx.c_core.base[lhs].ptr = (uintptr_t)c_lhs;
        ctx.a_core.base[lhs].ptr = (uintptr_t)a_lhs;
        run_c(&ctx);
        run_asm(&ctx);
        tv_string* r[4] = { (tv_string*)ctx.c_core.base[dref].ptr, (tv_string*)ctx.c_core.base[dk].ptr,
                            (tv_string*)ctx.a_core.base[dref].ptr, (tv_string*)ctx.a_core.base[dk].ptr };
        int bad = 0;
        for (int j = 0; j < 4; j++) if (!r[j] || r[j]->len == 0) bad = 1;
        for (int j = 1; j < 4 && !bad; j++)
            if (r[j]->len != r[0]->len || memcmp(r[j]->data, r[0]->data, (size_t)r[0]->len) != 0) bad = 1;
        if (!bad && variant <= 2) {
            char want[64];
            if (variant == 0) snprintf(want, sizeof want, "xabc");
            else if (variant == 1) snprintf(want, sizeof want, "x%d", (int)(int32_t)(uint32_t)bits);
            else snprintf(want, sizeof want, "x%u", (unsigned)(uint32_t)bits);
            if (strlen(want) != (size_t)r[0]->len || memcmp(want, r[0]->data, (size_t)r[0]->len) != 0) {
                fprintf(stderr, "  ABSOLUTE %s trial %d: got '%s' want '%s'\n", names[variant], trial, (const char*)r[0]->data, want);
                bad = 1;
            }
        }
        if (bad) {
            fprintf(stderr, "  MISMATCH %s trial %d: bits=%016llx  C ref='%s' C k='%s'  ASM ref='%s' ASM k='%s'\n",
                    names[variant], trial, (unsigned long long)bits,
                    r[0] ? (const char*)r[0]->data : "(null)", r[1] ? (const char*)r[1]->data : "(null)",
                    r[2] ? (const char*)r[2]->data : "(null)", r[3] ? (const char*)r[3]->data : "(null)");
            failures++;
        }
        dual_ctx_destroy(&ctx);
        free(lit->data); free(lit); prog->strings = NULL; prog->num_strings = 0;
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(names[variant], failures);
}
static void test_for_family(int op) {
    const char* name = op == FORII ? "FORII" : op == FORIU ? "FORIU" : op == FORLI ? "FORLI" : "FORLU";
    int failures = 0;
    static const uint64_t edge[][3] = {
        { 0, 0, 1 }, { 0, 1, 1 }, { 5, 5, 1 }, { 4, 5, 1 }, { 6, 5, 1 },
        { 0xFFFFFFFFFFFFFFFFull, 0, 1 }, { 0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull, 1 },
        { 0xFFFFFFFFFFFFFFFEull, 0xFFFFFFFFFFFFFFFFull, 1 }, { 0xFFFFFFFFFFFFFFFFull, 5, 1 },
        { 0x8000000000000000ull, 0, 1 }, { 0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull, 1 },
        { 0, 10, 3 }, { 9, 10, 3 }, { 3, 0, 0xFFFFFFFFFFFFFFFFull }, { 0, 10, 0 },
    };
    const int nedge = (int)(sizeof(edge) / sizeof(edge[0]));
    for (int trial = 0; trial < NUM_TRIALS + nedge; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);
        uint64_t i, lim, st;
        if (trial < nedge) { i = edge[trial][0]; lim = edge[trial][1]; st = edge[trial][2]; }
        else if (trial % 3 == 0) { i = rng64() % 64; lim = rng64() % 64; st = rng64() % 4; }
        else { i = rng64(); lim = rng64(); st = rng64() % 8; }
        code_buf[0] = make_ad(op, 0, 1 + BCBIAS_J);
        code_buf[1] = make_ad(MOV_RI, 3, 1);
        code_buf[2] = make_abc(EXIT, 0, 0, 0);
        ctx.c_core.base[0].u64 = i; ctx.c_core.base[1].u64 = lim; ctx.c_core.base[2].u64 = st; ctx.c_core.base[3].u64 = 0;
        ctx.a_core.base[0].u64 = i; ctx.a_core.base[1].u64 = lim; ctx.a_core.base[2].u64 = st; ctx.a_core.base[3].u64 = 0;
        run_c(&ctx);
        run_asm(&ctx);
        uint64_t c0 = ctx.c_core.base[0].u64, c3 = ctx.c_core.base[3].u64;
        int is_l = (op == FORLI || op == FORLU), is_s = (op == FORII || op == FORLI);
        uint64_t want0 = is_l ? i + st : i;
        int lt = is_s ? ((int64_t)want0 < (int64_t)lim) : (want0 < lim);
        uint64_t want3 = is_l ? (lt ? 0 : 1) : (lt ? 1 : 0);
        if (c0 != want0 || c3 != want3) {
            fprintf(stderr, "  CONTRACT %s trial %d: i=%llx lim=%llx st=%llx -> r0=%llx (want %llx) r3=%llu (want %llu)\n", name, trial,
                    (unsigned long long)i, (unsigned long long)lim, (unsigned long long)st, (unsigned long long)c0, (unsigned long long)want0, (unsigned long long)c3, (unsigned long long)want3);
            failures++;
        }
        failures += check_reg(name, trial, 0, &ctx.c_core, &ctx.a_core);
        failures += check_reg(name, trial, 3, &ctx.c_core, &ctx.a_core);
        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}
static void test_array_get_i_esize(uint8_t esize) {
    char name[64];
    snprintf(name, sizeof(name), "ARRAY_GET_N_I (esize=%u)", esize);
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        uint64_t arr_len = 10;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, arr_len, esize, 0);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, arr_len, esize, 0);
        assert(c_arr && a_arr);

        uint8_t idx = rng64() % arr_len;
        uint8_t dst = 0, arr_reg = 1;

        code_buf[0] = make_abc(ARRAY_GET_N_I, dst, arr_reg, idx);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;
        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_array_get_r_esize(uint8_t esize) {
    char name[64];
    snprintf(name, sizeof(name), "ARRAY_GET_N_R (esize=%u)", esize);
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        uint64_t arr_len = 10;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, arr_len, esize, 0);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, arr_len, esize, 0);
        assert(c_arr && a_arr);

        uint64_t idx = rng64() % arr_len;
        uint8_t dst = 0, arr_reg = 1, idx_reg = 2;

        code_buf[0] = make_abc(ARRAY_GET_N_R, dst, arr_reg, idx_reg);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;
        ctx.c_core.base[idx_reg].u64 = idx;

        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;
        ctx.a_core.base[idx_reg].u64 = idx;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_array_set_rr_esize(uint8_t esize) {
    char name[64];
    snprintf(name, sizeof(name), "ARRAY_SET_N_RR (esize=%u)", esize);
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        uint64_t arr_len = 10;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, arr_len, esize, 0);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, arr_len, esize, 0);
        assert(c_arr && a_arr);

        uint64_t idx = rng64() % arr_len;
        uint64_t write_val = rng64();
        uint8_t arr_reg = 0, idx_reg = 1, val_reg = 2;

        code_buf[0] = make_abc(ARRAY_SET_N_RR, arr_reg, idx_reg, val_reg);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;
        ctx.c_core.base[idx_reg].u64 = idx;
        ctx.c_core.base[val_reg].u64 = write_val;

        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;
        ctx.a_core.base[idx_reg].u64 = idx;
        ctx.a_core.base[val_reg].u64 = write_val;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_elem = 0, a_elem = 0;
        switch (esize) {
            case 1: c_elem = c_arr->data[idx]; a_elem = a_arr->data[idx]; break;
            case 2: memcpy(&c_elem, c_arr->data + idx * 2, 2);
                    memcpy(&a_elem, a_arr->data + idx * 2, 2); break;
            case 4: memcpy(&c_elem, c_arr->data + idx * 4, 4);
                    memcpy(&a_elem, a_arr->data + idx * 4, 4); break;
            case 8: memcpy(&c_elem, c_arr->data + idx * 8, 8);
                    memcpy(&a_elem, a_arr->data + idx * 8, 8); break;
        }
        if (c_elem != a_elem) {
            fprintf(stderr, "  MISMATCH %s trial %d: arr[%llu] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, (unsigned long long)idx,
                    (unsigned long long)c_elem,
                    (unsigned long long)a_elem);
            failures++;
        }

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_array_set_ir_esize(uint8_t esize) {
    char name[64];
    snprintf(name, sizeof(name), "ARRAY_SET_IR (esize=%u)", esize);
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        uint64_t arr_len = 10;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, arr_len, esize, 0);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, arr_len, esize, 0);
        assert(c_arr && a_arr);

        uint64_t idx = rng64() % arr_len;
        uint8_t imm_val = rng64() & 0xFF;
        uint8_t arr_reg = 0, idx_reg = 1;

        code_buf[0] = make_abc(ARRAY_SET_IR, arr_reg, idx_reg, imm_val);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;
        ctx.c_core.base[idx_reg].u64 = idx;

        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;
        ctx.a_core.base[idx_reg].u64 = idx;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_elem = 0, a_elem = 0;
        switch (esize) {
            case 1: c_elem = c_arr->data[idx]; a_elem = a_arr->data[idx]; break;
            case 2: memcpy(&c_elem, c_arr->data + idx * 2, 2);
                    memcpy(&a_elem, a_arr->data + idx * 2, 2); break;
            case 4: memcpy(&c_elem, c_arr->data + idx * 4, 4);
                    memcpy(&a_elem, a_arr->data + idx * 4, 4); break;
            case 8: memcpy(&c_elem, c_arr->data + idx * 8, 8);
                    memcpy(&a_elem, a_arr->data + idx * 8, 8); break;
        }
        if (c_elem != a_elem) {
            fprintf(stderr, "  MISMATCH %s trial %d: arr[%llu] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, (unsigned long long)idx,
                    (unsigned long long)c_elem,
                    (unsigned long long)a_elem);
            failures++;
        }

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_array_length(void) {
    const char* name = "ARRAY_LENGTH";
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        uint64_t arr_len = (rng64() % 100) + 1;
        uint8_t esize = 8;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, arr_len, esize, 0);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, arr_len, esize, 0);
        assert(c_arr && a_arr);

        uint8_t dst = 0, arr_reg = 1;

        code_buf[0] = make_abc(ARRAY_LENGTH, dst, arr_reg, 0);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;
        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, trial, dst, &ctx.c_core, &ctx.a_core);

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_array_set_ri_esize(uint8_t esize) {
    char name[64];
    snprintf(name, sizeof(name), "ARRAY_SET_N_RI (esize=%u)", esize);
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        uint64_t arr_len = 10;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, arr_len, esize, 0);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, arr_len, esize, 0);
        assert(c_arr && a_arr);

        uint8_t idx = rng64() % arr_len;
        uint64_t write_val = rng64();
        uint8_t arr_reg = 0, val_reg = 2;

        code_buf[0] = make_abc(ARRAY_SET_N_RI, arr_reg, idx, val_reg);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;
        ctx.c_core.base[val_reg].u64 = write_val;

        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;
        ctx.a_core.base[val_reg].u64 = write_val;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_elem = 0, a_elem = 0;
        switch (esize) {
            case 1: c_elem = c_arr->data[idx]; a_elem = a_arr->data[idx]; break;
            case 2: memcpy(&c_elem, c_arr->data + idx * 2, 2);
                    memcpy(&a_elem, a_arr->data + idx * 2, 2); break;
            case 4: memcpy(&c_elem, c_arr->data + idx * 4, 4);
                    memcpy(&a_elem, a_arr->data + idx * 4, 4); break;
            case 8: memcpy(&c_elem, c_arr->data + idx * 8, 8);
                    memcpy(&a_elem, a_arr->data + idx * 8, 8); break;
        }
        if (c_elem != a_elem) {
            fprintf(stderr, "  MISMATCH %s trial %d: arr[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, idx,
                    (unsigned long long)c_elem,
                    (unsigned long long)a_elem);
            failures++;
        }

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}

static void test_array_set_ii_esize(uint8_t esize) {
    char name[64];
    snprintf(name, sizeof(name), "ARRAY_SET_II (esize=%u)", esize);
    int failures = 0;

    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        uint32_t code_buf[8] = {0};
        tv_loaded_program* prog = create_structured_program(code_buf, 8);
        dual_ctx ctx;
        dual_ctx_init(&ctx, prog);
        dual_ctx_reset_regs(&ctx);

        uint64_t arr_len = 10;
        tv_array* c_arr = alloc_test_array(ctx.c_gc, arr_len, esize, 0);
        tv_array* a_arr = alloc_test_array(ctx.a_gc, arr_len, esize, 0);
        assert(c_arr && a_arr);

        uint8_t idx = rng64() % arr_len;
        uint8_t imm_val = rng64() & 0xFF;
        uint8_t arr_reg = 0;

        code_buf[0] = make_abc(ARRAY_SET_II, arr_reg, idx, imm_val);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[arr_reg].ptr = (uintptr_t)c_arr;

        ctx.a_core.base[arr_reg].ptr = (uintptr_t)a_arr;

        run_c(&ctx);
        run_asm(&ctx);

        uint64_t c_elem = 0, a_elem = 0;
        switch (esize) {
            case 1: c_elem = c_arr->data[idx]; a_elem = a_arr->data[idx]; break;
            case 2: memcpy(&c_elem, c_arr->data + idx * 2, 2);
                    memcpy(&a_elem, a_arr->data + idx * 2, 2); break;
            case 4: memcpy(&c_elem, c_arr->data + idx * 4, 4);
                    memcpy(&a_elem, a_arr->data + idx * 4, 4); break;
            case 8: memcpy(&c_elem, c_arr->data + idx * 8, 8);
                    memcpy(&a_elem, a_arr->data + idx * 8, 8); break;
        }
        if (c_elem != a_elem) {
            fprintf(stderr, "  MISMATCH %s trial %d: arr[%u] C=0x%016llx ASM=0x%016llx\n",
                    name, trial, idx,
                    (unsigned long long)c_elem,
                    (unsigned long long)a_elem);
            failures++;
        }

        dual_ctx_destroy(&ctx);
        free_structured_program(prog);
        if (failures >= 3) break;
    }
    test_result(name, failures);
}


static void canary_absolute(void) {
    uint32_t code_buf[8] = {0};
    tv_loaded_program* prog = create_structured_program(code_buf, 8);
    dual_ctx ctx;
    dual_ctx_init(&ctx, prog);
    dual_ctx_reset_regs(&ctx);
    ctx.c_core.base[1].u64 = 40; ctx.c_core.base[2].u64 = 2;
    ctx.a_core.base[1].u64 = 40; ctx.a_core.base[2].u64 = 2;
    code_buf[0] = make_abc(ADD_IU_RR, 7, 1, 2);
    code_buf[1] = make_abc(EXIT, 0, 0, 0);
    run_c(&ctx); run_asm(&ctx);
    if (ctx.c_core.base[7].u64 != 42 || ctx.a_core.base[7].u64 != 42) {
        fprintf(stderr, "CANARY FAILED: post-init mutation not executed "
                "(C=%llu ASM=%llu, want 42) -- all parity below would be vacuous\n",
                (unsigned long long)ctx.c_core.base[7].u64,
                (unsigned long long)ctx.a_core.base[7].u64);
        exit(1);
    }
    dual_ctx_destroy(&ctx);
    free_structured_program(prog);
    printf("canary: post-init mutation reaches execution on both engines\n");
}

int main(void) {
    printf("=== ASM Structured Parity Fuzzer ===\n");
    printf("Testing struct/class/array ops × %d trials each\n\n", NUM_TRIALS);

    tv_asm_dispatch_init();

    canary_absolute();

    printf("--- Struct ops ---\n");
    test_struct_get_i();
    test_struct_get_r();
    test_struct_set_i();
    test_struct_set_r();

    printf("--- Class ops ---\n");
    test_class_get_i();
    test_class_get_r();
    test_class_set_i();
    test_class_set_barrier_parity(0);
    test_class_set_barrier_parity(1);
    test_array_set_ptr_barrier_parity(0);
    test_array_set_ptr_barrier_parity(1);
    for (int v = 0; v < 5; v++) test_str_cat_k_parity(v);
    test_for_family(FORII); test_for_family(FORIU); test_for_family(FORLI); test_for_family(FORLU);

    printf("--- Array ops (esize=1) ---\n");
    test_array_get_i_esize(1);
    test_array_get_r_esize(1);
    test_array_set_rr_esize(1);
    test_array_set_ri_esize(1);
    test_array_set_ir_esize(1);
    test_array_set_ii_esize(1);

    printf("--- Array ops (esize=2) ---\n");
    test_array_get_i_esize(2);
    test_array_get_r_esize(2);
    test_array_set_rr_esize(2);
    test_array_set_ri_esize(2);
    test_array_set_ir_esize(2);
    test_array_set_ii_esize(2);

    printf("--- Array ops (esize=4) ---\n");
    test_array_get_i_esize(4);
    test_array_get_r_esize(4);
    test_array_set_rr_esize(4);
    test_array_set_ri_esize(4);
    test_array_set_ir_esize(4);
    test_array_set_ii_esize(4);

    printf("--- Array ops (esize=8) ---\n");
    test_array_get_i_esize(8);
    test_array_get_r_esize(8);
    test_array_set_rr_esize(8);
    test_array_set_ri_esize(8);
    test_array_set_ir_esize(8);
    test_array_set_ii_esize(8);

    printf("--- Array push ---\n");
    test_array_push_parity(1, 0, 0);
    test_array_push_parity(2, 0, 0);
    test_array_push_parity(4, 0, 0);
    test_array_push_parity(8, 0, 0);
    test_array_push_parity(8, 1, 0);
    test_array_push_parity(4, 0, 1);
    test_array_push_parity(8, 1, 1);

    printf("--- Array misc ---\n");
    test_array_length();

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);

    return tests_failed > 0 ? 1 : 0;
}
