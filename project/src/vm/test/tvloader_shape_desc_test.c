
#include "../tvbc.h"
#include "../tvloader.h"
#include "../typev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_run    = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static void test_result(const char* name, int ok) {
    tests_run++;
    if (ok) {
        printf("  PASS: %s\n", name);
        tests_passed++;
    } else {
        fprintf(stderr, "  FAIL: %s\n", name);
        tests_failed++;
    }
}

static const tv_shape_descriptor_entry* shape_desc_at(
    const tv_loaded_function* fn, uint32_t pc_offset) {
    for (uint16_t i = 0; i < fn->n_shape_descs; i++)
        if (fn->shape_desc_data[i].pc_offset == pc_offset)
            return &fn->shape_desc_data[i];
    return NULL;
}


typedef struct {
    uint8_t*  buf;
    size_t    cap;
    size_t    pos;
} writer;

static void w_init(writer* w_, size_t cap) {
    w_->buf = calloc(cap, 1);
    w_->cap = cap;
    w_->pos = 0;
}

static void w_free(writer* w_) { free(w_->buf); }

static void w_u8(writer* w_, uint8_t v) {
    w_->buf[w_->pos++] = v;
}
static void w_u16(writer* w_, uint16_t v) {
    w_->buf[w_->pos++] = v & 0xFF;
    w_->buf[w_->pos++] = (v >> 8) & 0xFF;
}
static void w_u32(writer* w_, uint32_t v) {
    w_->buf[w_->pos++] = v & 0xFF;
    w_->buf[w_->pos++] = (v >> 8) & 0xFF;
    w_->buf[w_->pos++] = (v >> 16) & 0xFF;
    w_->buf[w_->pos++] = (v >> 24) & 0xFF;
}


static void build_minimal_v17(writer* w_, int with_descriptors) {
    w_u32(w_, TVBC_MAGIC);
    w_u16(w_, TVBC_VERSION);
    w_u16(w_, 0);
    w_u16(w_, 0);
    w_u16(w_, 0);
    w_u16(w_, 0);
    w_u16(w_, 1);
    w_u16(w_, 1);
    w_u16(w_, 0);
    w_u16(w_, 0);
    w_u16(w_, 0);
    w_u16(w_, 0);


    w_u32(w_, 42);
    w_u8 (w_, 0);
    w_u16(w_, 0);
    w_u16(w_, 0);
    for (int i = 0; i < 8; i++) w_u32(w_, 0);

    w_u16(w_, 0xFFFF);
    w_u16(w_, 0);
    w_u32(w_, 4);
    w_u8 (w_, 0);
    w_u8 (w_, 0);
    w_u8 (w_, 0);
    w_u8 (w_, 4);
    w_u32(w_, 4 + 1 + 3);
    w_u16(w_, 0);
    w_u8 (w_, 0);
    for (int i = 0; i < 4; i++) {
        w_u32(w_, 0);
    }


    if (!with_descriptors) {
        w_u16(w_, 0);
        w_u16(w_, 0);
    }
    if (with_descriptors) {
        w_u16(w_, 2);
        w_u16(w_, 1);
        w_u32(w_, 42);
        w_u16(w_, 3);
        w_u32(w_, 42);
        w_u32(w_, 43);
        w_u32(w_, 44);

        w_u16(w_, 2);
        w_u32(w_, 1);
        w_u16(w_, 0);
        w_u16(w_, 0x01);
        w_u32(w_, 3);
        w_u16(w_, 1);
        w_u16(w_, 0x02);
    }
}


static void test_v17_load_and_lookup(void) {
    printf("\n[test 1] v0 binary loads and shape descriptors resolve by pc\n");
    writer w_;
    w_init(&w_, 4096);
    build_minimal_v17(&w_, 1);

    tv_loaded_program* prog = tv_load_buffer(w_.buf, w_.pos);
    test_result("tv_load_buffer succeeds on v0 binary", prog != NULL);
    if (!prog) goto cleanup;

    test_result("prog->version == TVBC_VERSION", prog->version == TVBC_VERSION);
    test_result("prog->num_classes == 1", prog->num_classes == 1);
    test_result("prog->class_shapes[0].uid == 42", prog->class_shapes[0].uid == 42);
    test_result("prog->num_functions == 1", prog->num_functions == 1);

    test_result("prog->num_shape_sets == 2", prog->num_shape_sets == 2);
    test_result("shape_sets[0].num_shapes == 1 (MONO)",
                prog->shape_sets[0].num_shapes == 1);
    test_result("shape_sets[0].class_uids[0] == 42",
                prog->shape_sets[0].class_uids[0] == 42);
    test_result("shape_sets[1].num_shapes == 3 (OLIGO)",
                prog->shape_sets[1].num_shapes == 3);
    test_result("shape_sets[1].class_uids[0] == 42",
                prog->shape_sets[1].class_uids[0] == 42);
    test_result("shape_sets[1].class_uids[2] == 44",
                prog->shape_sets[1].class_uids[2] == 44);

    tv_loaded_function* fn = &prog->functions[0];
    test_result("fn->n_shape_descs == 2", fn->n_shape_descs == 2);
    test_result("fn->shape_desc_data != NULL", fn->shape_desc_data != NULL);

    const tv_shape_descriptor_entry* e = shape_desc_at(fn, 1);
    test_result("lookup pc=1 returns non-NULL", e != NULL);
    if (e) {
        test_result("lookup pc=1 shape_set_id == 0", e->shape_set_id == 0);
        test_result("lookup pc=1 flags & MONO",
                    (e->flags & TV_SHAPE_DESC_MONO) != 0);
    }

    e = shape_desc_at(fn, 3);
    test_result("lookup pc=3 returns non-NULL", e != NULL);
    if (e) {
        test_result("lookup pc=3 shape_set_id == 1", e->shape_set_id == 1);
        test_result("lookup pc=3 flags & OLIGO",
                    (e->flags & TV_SHAPE_DESC_OLIGO) != 0);
    }

    e = shape_desc_at(fn, 2);
    test_result("lookup pc=2 returns NULL (no descriptor)", e == NULL);

    e = shape_desc_at(fn, 999);
    test_result("lookup pc=999 returns NULL (out of range)", e == NULL);

    tv_program_free(prog);
cleanup:
    w_free(&w_);
}

static void test_v16_backward_compat(void) {
    printf("\n[test 2] v0 binary with EMPTY shape pools loads cleanly\n");
    writer w_;
    w_init(&w_, 4096);
    build_minimal_v17(&w_, 0);

    tv_loaded_program* prog = tv_load_buffer(w_.buf, w_.pos);
    test_result("tv_load_buffer succeeds on empty-pool v0 binary", prog != NULL);
    if (!prog) goto cleanup;

    test_result("prog->version == TVBC_VERSION", prog->version == TVBC_VERSION);
    test_result("prog->num_shape_sets == 0 (empty pool)",
                prog->num_shape_sets == 0);
    test_result("prog->shape_sets == NULL", prog->shape_sets == NULL);
    test_result("fn->n_shape_descs == 0", prog->functions[0].n_shape_descs == 0);
    test_result("fn->shape_desc_data == NULL",
                prog->functions[0].shape_desc_data == NULL);

    const tv_shape_descriptor_entry* e = shape_desc_at(&prog->functions[0], 0);
    test_result("lookup on descriptor-less fn returns NULL", e == NULL);

    tv_program_free(prog);
cleanup:
    w_free(&w_);
}

static void test_invalid_descriptor_rejected(void) {
    printf("\n[test 3] v0 with out-of-range shape_set_id is rejected\n");

    writer w_;
    w_init(&w_, 4096);

    w_u32(&w_, TVBC_MAGIC);
    w_u16(&w_, TVBC_VERSION); w_u16(&w_, 0);
    w_u16(&w_, 0);    w_u16(&w_, 0);
    w_u16(&w_, 0);    w_u16(&w_, 0);
    w_u16(&w_, 1);    w_u16(&w_, 0);
    w_u16(&w_, 0);    w_u16(&w_, 0);
    w_u16(&w_, 0);

    w_u16(&w_, 0xFFFF);
    w_u16(&w_, 0);
    w_u32(&w_, 4);
    w_u8 (&w_, 0); w_u8(&w_, 0); w_u8(&w_, 0); w_u8(&w_, 4);
    w_u32(&w_, 8);
    w_u16(&w_, 0);
    w_u8 (&w_, 0);
    for (int i = 0; i < 4; i++) w_u32(&w_, 0);

    w_u16(&w_, 0);
    w_u16(&w_, 1);
    w_u32(&w_, 0);
    w_u16(&w_, 99);
    w_u16(&w_, 0x01);

    tv_loaded_program* prog = tv_load_buffer(w_.buf, w_.pos);
    test_result("tv_load_buffer rejects invalid shape_set_id", prog == NULL);

    w_free(&w_);
}

/* A minimal loadable image with one struct of `nfields` fields, every third one a pointer and
   every fourth one nullable, and one trivial function. */
static void build_struct_image(writer* w_, uint16_t nfields) {
    w_u32(w_, TVBC_MAGIC);
    w_u16(w_, TVBC_VERSION);
    w_u16(w_, 0);          /* flags */
    w_u16(w_, 0);          /* num_strings */
    w_u16(w_, 0);          /* num_globals */
    w_u16(w_, 1);          /* num_structs */
    w_u16(w_, 0);          /* num_classes */
    w_u16(w_, 1);          /* num_functions */
    w_u16(w_, 0);          /* entry_func_index */
    w_u16(w_, 0);          /* num_method_slots */
    w_u16(w_, 0);          /* num_method_names */
    w_u16(w_, 0);          /* ffi_table_count */

    /* struct shape 0 */
    w_u16(w_, nfields);
    for (uint16_t f = 0; f < nfields; f++) {
        w_u8(w_, f % 3 == 0 ? TV_TAG_PTR : TV_TAG_SCALAR);
        w_u8(w_, 0);       /* sub */
        w_u8(w_, f % 4 == 0 ? FIELD_FLAG_NULLABLE : 0);
    }

    /* function 0 */
    w_u16(w_, 0xFFFF);     /* name_index */
    w_u16(w_, 0);          /* const_pool_slots */
    w_u32(w_, 1);          /* code_size */
    w_u8 (w_, 0);          /* num_params */
    w_u8 (w_, 0);          /* num_returns */
    w_u8 (w_, 0);          /* flags */
    w_u8 (w_, 4);          /* max_reg */
    w_u32(w_, 4 + 1 + 3);  /* framesize */
    w_u16(w_, 0);          /* gc_map_count */
    w_u8 (w_, 0);          /* has_bnt */
    w_u32(w_, 0);          /* code word 0 */

    w_u16(w_, 0);          /* num_shape_sets */
    w_u16(w_, 0);          /* fn0 n_shape_descs */
}

static void test_struct_declaration_order_layout(void) {
    printf("\n[test 5] a struct's slots are its fields, in declaration order\n");

    writer ok;
    w_init(&ok, 8192);
    build_struct_image(&ok, 13);
    tv_loaded_program* prog = tv_load_buffer(ok.buf, ok.pos);
    test_result("13-field shape loads", prog != NULL);
    if (prog) {
        tv_loaded_struct_shape* sh = &prog->struct_shapes[0];
        test_result("data_size is 8 bytes per field", sh->data_size == 13 * 8);
        test_result("both bitmaps span every field", sh->ptrbm_bytes == 2 && sh->nullbm_bytes == 2);
        int ptr_ok = 1, null_ok = 1;
        for (unsigned f = 0; f < 13; f++) {
            ptr_ok &= ((sh->cached_ptrbm[f / 8] >> (f % 8)) & 1) == (f % 3 == 0);
            null_ok &= ((sh->cached_init_nullbm[f / 8] >> (f % 8)) & 1) == (f % 4 == 0);
        }
        test_result("pointer bit i is field i", ptr_ok);
        test_result("null bit i is field i", null_ok);
        tv_struct* t = (tv_struct*)sh->tmpl.image;
        test_result("object width is the field count", t->nfields == 13);
        test_result("template size holds consecutive fields then the null bitmap",
                    sh->tmpl.total_size == sh->tmpl.data_offset + 13 * 8 + 2);
        test_result("a pointer field makes the object traversable", t->header.type == TV_OBJ_STRUCT + 1);
        tv_program_free(prog);
    }
    w_free(&ok);

    writer most;
    w_init(&most, 8192);
    build_struct_image(&most, 255);
    prog = tv_load_buffer(most.buf, most.pos);
    test_result("255 fields load", prog != NULL);
    if (prog) tv_program_free(prog);
    w_free(&most);

    writer over;
    w_init(&over, 8192);
    build_struct_image(&over, 256);
    prog = tv_load_buffer(over.buf, over.pos);
    test_result("256 fields are refused", prog == NULL);
    if (prog) tv_program_free(prog);
    w_free(&over);
}

static void test_previous_version_refused(void) {
    printf("\n[test 5b] a file of the previous format is refused, not read as this one\n");
    writer w_;
    w_init(&w_, 8192);
    build_struct_image(&w_, 2);
    w_.buf[4] = (uint8_t)(TVBC_VERSION - 1);
    tv_loaded_program* prog = tv_load_buffer(w_.buf, w_.pos);
    test_result("version 4 is refused", prog == NULL);
    if (prog) tv_program_free(prog);
    w_free(&w_);
}

static void test_bad_entry_func_index_rejected(void) {
    printf("\n[test 6] entry_func_index must be < num_functions\n");
    /* build_minimal_v17 sets num_functions=1, entry=0 (byte 18). Patch the
       entry to 1 (== num_functions) and to 0xFFFF; both are out of range. */
    const uint16_t bad[] = { 1, 0xFFFF };
    for (size_t i = 0; i < sizeof(bad)/sizeof(bad[0]); i++) {
        writer w_;
        w_init(&w_, 4096);
        build_minimal_v17(&w_, 0);
        w_.buf[18] = (uint8_t)(bad[i] & 0xFF);
        w_.buf[19] = (uint8_t)(bad[i] >> 8);
        tv_loaded_program* p = tv_load_buffer(w_.buf, w_.pos);
        char label[64];
        snprintf(label, sizeof(label), "entry_func_index %u is refused", bad[i]);
        test_result(label, p == NULL);
        if (p) tv_program_free(p);
        w_free(&w_);
    }
}

static void test_pre_v20_rejected(void) {
    printf("\n[test 4] non-zero versions are rejected (epoch v0)\n");
    const uint16_t old_versions[] = { 16, 17, 18, 19, 20 };
    for (size_t i = 0; i < sizeof(old_versions)/sizeof(old_versions[0]); i++) {
        writer w_;
        w_init(&w_, 4096);
        build_minimal_v17(&w_, 1);
        w_.buf[4] = (uint8_t)(old_versions[i] & 0xFF);
        w_.buf[5] = (uint8_t)(old_versions[i] >> 8);
        tv_loaded_program* prog = tv_load_buffer(w_.buf, w_.pos);
        char label[64];
        snprintf(label, sizeof(label), "v%u binary is rejected", old_versions[i]);
        test_result(label, prog == NULL);
        w_free(&w_);
    }
}

int main(void) {
    printf("=== tvloader_shape_desc_test — loader integration ===\n");

    test_v17_load_and_lookup();
    test_v16_backward_compat();
    test_invalid_descriptor_rejected();
    test_pre_v20_rejected();
    test_struct_declaration_order_layout();
    test_previous_version_refused();
    test_bad_entry_func_index_rejected();

    printf("\n----- tvloader_shape_desc_test summary -----\n");
    printf("  run    : %d\n", tests_run);
    printf("  passed : %d\n", tests_passed);
    printf("  failed : %d\n", tests_failed);

    return tests_failed == 0 ? 0 : 1;
}
