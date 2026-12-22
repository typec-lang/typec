
#include "tvloader.h"
#include "tv_malloc.h"
#include "typev.h"
#include "tv_utf8.h"
#include "tcffi/tvffi.h"
#include "tcffi/tvffi_plugin.h"
#include "env/env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>


_Static_assert(sizeof(tv_loaded_function) == 64, "dasc stride: tv_loaded_function must stay 64 bytes");
_Static_assert(offsetof(tv_loaded_function, base) == 24, "dasc: base must stay at byte 24 (ASM reads ->base for KBASE)");

typedef struct tv_reader {
    const uint8_t* data;
    size_t         size;
    size_t         pos;
} tv_reader;

static void reader_init(tv_reader* r, const uint8_t* data, size_t size) {
    r->data = data;
    r->size = size;
    r->pos  = 0;
}

static int reader_has(const tv_reader* r, size_t bytes) {
    return (r->pos + bytes) <= r->size;
}

static uint8_t read_u8(tv_reader* r) {
    if (!reader_has(r, 1)) {
        fprintf(stderr, "tvloader: unexpected end of data at offset %zu (need u8)\n", r->pos);
        return 0;
    }
    return r->data[r->pos++];
}

static uint16_t read_u16(tv_reader* r) {
    if (!reader_has(r, 2)) {
        fprintf(stderr, "tvloader: unexpected end of data at offset %zu (need u16)\n", r->pos);
        return 0;
    }
    uint16_t val = (uint16_t)r->data[r->pos]
                 | ((uint16_t)r->data[r->pos + 1] << 8);
    r->pos += 2;
    return val;
}

static uint32_t read_u32(tv_reader* r) {
    if (!reader_has(r, 4)) {
        fprintf(stderr, "tvloader: unexpected end of data at offset %zu (need u32)\n", r->pos);
        return 0;
    }
    uint32_t val = (uint32_t)r->data[r->pos]
                 | ((uint32_t)r->data[r->pos + 1] << 8)
                 | ((uint32_t)r->data[r->pos + 2] << 16)
                 | ((uint32_t)r->data[r->pos + 3] << 24);
    r->pos += 4;
    return val;
}

static int read_bytes(tv_reader* r, uint8_t* dst, size_t count) {
    if (!reader_has(r, count)) {
        fprintf(stderr, "tvloader: unexpected end of data at offset %zu (need %zu bytes)\n",
                r->pos, count);
        return -1;
    }
    memcpy(dst, r->data + r->pos, count);
    r->pos += count;
    return 0;
}


/* A literal is built once per program, outside the collectors' cage: the
 * collectors ignore the pointer, so any process may hold, publish or send it
 * without a pin. */
static tv_string* literal_new(const char* d, uint32_t len) {
    tv_string* s = TV_MALLOC(sizeof(tv_string) + len + 1);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->header.type = TV_OBJ_STRING;
    atomic_store_explicit(&s->header._gc_immortal, 1, memory_order_relaxed);
    s->len = len;
    s->char_count = tv_utf8_codepoint_count((const uint8_t*)d, len);
    s->data = (uint8_t*)(s + 1);
    memcpy(s->data, d, len);
    s->data[len] = '\0';
    return s;
}

static int load_strings(tv_reader* r, tv_loaded_program* prog) {
    prog->strings = TV_CALLOC(prog->num_strings, sizeof(tv_loaded_string));
    if (!prog->strings && prog->num_strings > 0) return -1;

    for (uint16_t i = 0; i < prog->num_strings; i++) {
        uint32_t len = read_u32(r);
        char* buf = TV_MALLOC(len + 1);
        if (!buf) return -1;

        if (read_bytes(r, (uint8_t*)buf, len) != 0) {
            TV_FREE(buf);
            return -1;
        }
        buf[len] = '\0';

        prog->strings[i].length = len;
        prog->strings[i].data   = buf;
    }

    return tv_program_build_literals(prog);
}

int tv_program_build_literals(tv_loaded_program* prog) {
    if (prog->literals) return 0;
    prog->literals = TV_CALLOC(prog->num_strings ? prog->num_strings : 1, sizeof(tv_string*));
    if (!prog->literals) return -1;
    for (uint16_t i = 0; i < prog->num_strings; i++) {
        prog->literals[i] = literal_new(prog->strings[i].data, prog->strings[i].length);
        if (!prog->literals[i]) return -1;
    }
    prog->empty_literal = literal_new("", 0);
    return prog->empty_literal ? 0 : -1;
}

int tv_program_is_literal(const tv_loaded_program* prog, const void* p) {
    if (!prog || !p) return 0;
    if (p == (const void*)prog->empty_literal) return 1;
    for (uint16_t i = 0; i < prog->num_strings; i++)
        if ((const void*)prog->literals[i] == p) return 1;
    return 0;
}

void tv_program_free_literals(tv_loaded_program* prog) {
    if (prog->literals) {
        for (uint16_t i = 0; i < prog->num_strings; i++)
            TV_FREE(prog->literals[i]);
        TV_FREE(prog->literals);
        prog->literals = NULL;
    }
    TV_FREE(prog->empty_literal);
    prog->empty_literal = NULL;
}

int tv_derive_globals_ptr_count(tv_loaded_program* prog) {
    uint16_t n_ptr = 0;
    int seen_non_ptr = 0;
    for (uint16_t i = 0; i < prog->num_globals; i++) {
        if (prog->globals[i].type.tag == TV_TAG_PTR) {
            if (seen_non_ptr) {
                fprintf(stderr, "tvloader: pointer global at index %u after scalar global — "
                        "pointer globals must come first (slots 0..n-1)\n", i);
                return -1;
            }
            n_ptr++;
        } else {
            seen_non_ptr = 1;
        }
    }
    prog->n_ptr_globals = n_ptr;
    return 0;
}

static int load_globals(tv_reader* r, tv_loaded_program* prog) {
    prog->globals = TV_CALLOC(prog->num_globals, sizeof(tv_loaded_global));
    if (!prog->globals && prog->num_globals > 0) return -1;

    for (uint16_t i = 0; i < prog->num_globals; i++) {
        prog->globals[i].type.tag = read_u8(r);
        prog->globals[i].type.sub = read_u8(r);
    }
    return tv_derive_globals_ptr_count(prog);
}

int tv_derive_struct_shape(tv_loaded_struct_shape* shape, uint16_t shape_id) {
    shape->ptrbm_bytes = (uint16_t)((shape->num_fields + 7) / 8);
    if (shape->ptrbm_bytes > 0) {
        shape->cached_ptrbm = TV_CALLOC(shape->ptrbm_bytes, 1);
        if (!shape->cached_ptrbm) return -1;
        for (uint16_t j = 0; j < shape->num_fields; j++) {
            if (shape->fields[j].type.tag == TV_TAG_PTR)
                shape->cached_ptrbm[j / 8] |= (uint8_t)(1u << (j % 8));
        }
    } else {
        shape->cached_ptrbm = NULL;
    }

    {
        int has_nullable = 0;
        for (uint16_t j = 0; j < shape->num_fields; j++) {
            if (shape->fields[j].flags & FIELD_FLAG_NULLABLE) {
                has_nullable = 1;
                break;
            }
        }
        shape->nullbm_bytes = (uint16_t)((shape->num_fields + 7) / 8);
        shape->cached_init_nullbm = TV_CALLOC(shape->nullbm_bytes, 1);
        if (!shape->cached_init_nullbm && shape->nullbm_bytes) return -1;
        if (has_nullable) {
            for (uint16_t j = 0; j < shape->num_fields; j++) {
                if (shape->fields[j].flags & FIELD_FLAG_NULLABLE)
                    shape->cached_init_nullbm[j / 8] |= (uint8_t)(1u << (j % 8));
            }
        }
    }

    {
        size_t header_size = sizeof(tv_struct);
        size_t data_off = (header_size + 7) & ~(size_t)7;
        size_t total = data_off + shape->data_size + shape->nullbm_bytes;

        shape->tmpl.total_size  = total;
        shape->tmpl.copy_size   = header_size;
        shape->tmpl.data_offset = data_off;

        shape->tmpl.image = (uint8_t*)TV_CALLOC(1, shape->tmpl.copy_size);
        if (!shape->tmpl.image) return -1;

        tv_struct* tmpl_s = (tv_struct*)shape->tmpl.image;
        int has_ptr = 0;
        for (uint16_t k = 0; k < shape->ptrbm_bytes; k++) {
            if (shape->cached_ptrbm[k]) { has_ptr = 1; break; }
        }
        tmpl_s->header.type = TV_OBJ_STRUCT + has_ptr;
        tmpl_s->header._gc_gray = 0;
        tmpl_s->nfields  = (uint8_t)shape->num_fields;
        tmpl_s->shape_id = shape_id;
        memset(tmpl_s->ptrbm, 0, sizeof(tmpl_s->ptrbm));
        size_t copy_bytes = shape->ptrbm_bytes < sizeof(tmpl_s->ptrbm)
            ? shape->ptrbm_bytes : sizeof(tmpl_s->ptrbm);
        if (shape->cached_ptrbm && copy_bytes > 0) {
            memcpy(tmpl_s->ptrbm, shape->cached_ptrbm, copy_bytes);
        }
    }
    return 0;
}

static int load_struct_shapes(tv_reader* r, tv_loaded_program* prog) {
    prog->struct_shapes = TV_CALLOC(prog->num_structs, sizeof(tv_loaded_struct_shape));
    if (!prog->struct_shapes && prog->num_structs > 0) return -1;

    for (uint16_t i = 0; i < prog->num_structs; i++) {
        tv_loaded_struct_shape* shape = &prog->struct_shapes[i];
        shape->num_fields = read_u16(r);
        shape->data_size = (uint16_t)(shape->num_fields * 8);

        if (shape->num_fields > 255) {
            fprintf(stderr, "typev: struct shape %u has %u fields (max 255)\n",
                    i, shape->num_fields);
            return -1;
        }

        shape->fields = TV_CALLOC(shape->num_fields, sizeof(tv_struct_field_shape));
        if (!shape->fields && shape->num_fields > 0) return -1;

        for (uint16_t j = 0; j < shape->num_fields; j++) {
            shape->fields[j].type.tag     = read_u8(r);
            shape->fields[j].type.sub     = read_u8(r);
            shape->fields[j].flags        = read_u8(r);
        }

        if (tv_derive_struct_shape(shape, i) != 0) return -1;
    }
    return 0;
}

int tv_derive_class_shape(tv_loaded_class_shape* cls, uint16_t class_id,
                          uint16_t num_method_slots) {
    {
        int has_nullable = 0;
        for (uint8_t j = 0; j < cls->num_fields; j++) {
            if (cls->fields[j].flags & FIELD_FLAG_NULLABLE) {
                has_nullable = 1;
                break;
            }
        }
        cls->nullbm_bytes = (cls->num_fields + 7) / 8;
        cls->cached_init_nullbm = TV_CALLOC(cls->nullbm_bytes, 1);
        if (!cls->cached_init_nullbm && cls->nullbm_bytes) return -1;
        if (has_nullable) {
            for (uint8_t j = 0; j < cls->num_fields; j++) {
                if (cls->fields[j].flags & FIELD_FLAG_NULLABLE) {
                    cls->cached_init_nullbm[j / 8] |= (1 << (j % 8));
                }
            }
        }
    }

    {
        if ((size_t)cls->num_fields * 8 + sizeof(tv_class) > 4088) {
            fprintf(stderr, "tvloader: class %u data span %zu exceeds the "
                    "null-fault window invariant (max 4088)\n",
                    class_id, (size_t)cls->num_fields * 8 + sizeof(tv_class));
            return -1;
        }
        size_t gmethods_bytes = (size_t)num_method_slots * sizeof(uint32_t);
        size_t bm_bytes = (size_t)cls->method_name_bm_size * sizeof(uint64_t);
        size_t foffset_bytes = (size_t)cls->num_fields * sizeof(uint16_t);
        size_t data_bytes = (size_t)cls->num_fields * 8;

        size_t gmethods_off = sizeof(tv_class);
        size_t after_gmethods = gmethods_off + gmethods_bytes;
        size_t bm_off = (after_gmethods + 7) & ~(size_t)7;
        size_t foffset_off = bm_off + bm_bytes;
        size_t after_foffset = foffset_off + foffset_bytes;
        size_t data_off = (after_foffset + 7) & ~(size_t)7;
        size_t lean_data_off = sizeof(tv_class);
        size_t lean_total = lean_data_off + data_bytes + cls->nullbm_bytes;

        size_t copy_size = data_off;

        cls->tmpl.total_size = lean_total;
        cls->tmpl.copy_size  = sizeof(tv_class);
        cls->tmpl.gmethods_offset       = 0;
        cls->tmpl.method_name_bm_offset = 0;
        cls->tmpl.foffset_offset        = 0;
        cls->tmpl.data_offset           = (cls->num_fields > 0) ? lean_data_off : 0;

        cls->tmpl.image = (uint8_t*)TV_CALLOC(1, copy_size);
        if (!cls->tmpl.image) return -1;

        tv_class* tmpl_c = (tv_class*)cls->tmpl.image;
        uint64_t cls_has_ptrs = cls->ptr_bitmap[0] | cls->ptr_bitmap[1] |
                                cls->ptr_bitmap[2] | cls->ptr_bitmap[3];
        tmpl_c->header.type = TV_OBJ_CLASS + !!cls_has_ptrs;
        tmpl_c->header._gc_gray = 0;
        size_t rounded = (lean_total + TVGC_CELL_SIZE - 1) & ~(size_t)(TVGC_CELL_SIZE - 1);
        tmpl_c->uid = cls->uid;
        tmpl_c->nfields = cls->num_fields;
        tmpl_c->nmethods = num_method_slots;
        tmpl_c->method_name_bm_size = cls->method_name_bm_size;
        tmpl_c->ptrbm = cls->ptr_bitmap;
        tmpl_c->gmethods = (num_method_slots > 0) ? (uint32_t*)(cls->tmpl.image + gmethods_off) : NULL;
        tmpl_c->method_name_bm = (cls->method_name_bm_size > 0) ? (uint64_t*)(cls->tmpl.image + bm_off) : NULL;
        tmpl_c->foffset = (cls->num_fields > 0) ? (uint16_t*)(cls->tmpl.image + foffset_off) : NULL;

        if (num_method_slots > 0) {
            uint32_t* gm = (uint32_t*)(cls->tmpl.image + gmethods_off);
            for (uint16_t si = 0; si < num_method_slots; si++) {
                gm[si] = UINT32_MAX;
            }
            for (uint16_t mi = 0; mi < cls->num_methods; mi++) {
                uint16_t slot = cls->methods[mi].method_id;
                uint16_t func_idx = cls->methods[mi].func_index;
                if (slot < num_method_slots) {
                    gm[slot] = func_idx;
                }
            }
        }

        if (bm_bytes > 0 && cls->method_name_bm) {
            memcpy(cls->tmpl.image + bm_off, cls->method_name_bm, bm_bytes);
        }

        if (cls->num_fields > 0) {
            uint16_t* fo = (uint16_t*)(cls->tmpl.image + foffset_off);
            for (uint8_t fi = 0; fi < cls->num_fields; fi++) {
                fo[fi] = fi * 8;
            }
        }

        cls->tmpl.full_image = NULL;
        cls->tmpl.full_cells = 0;
        if (rounded <= TV_CLASS_FULLIMG_CAP) {
            uint8_t* fimg = (uint8_t*)TV_CALLOC(1, rounded);
            if (!fimg) return -1;
            memcpy(fimg, cls->tmpl.image, sizeof(tv_class));
            if (cls->nullbm_bytes > 0 && cls->cached_init_nullbm) {
                memcpy(fimg + lean_data_off + data_bytes,
                       cls->cached_init_nullbm, cls->nullbm_bytes);
            }
            cls->tmpl.full_image = fimg;
            cls->tmpl.full_cells = (uint32_t)(rounded / TVGC_CELL_SIZE);
        }
    }
    return 0;
}

static int load_class_shapes(tv_reader* r, tv_loaded_program* prog) {
    prog->class_shapes = TV_CALLOC(prog->num_classes, sizeof(tv_loaded_class_shape));
    if (!prog->class_shapes && prog->num_classes > 0) return -1;

    for (uint16_t i = 0; i < prog->num_classes; i++) {
        tv_loaded_class_shape* cls = &prog->class_shapes[i];
        cls->uid         = read_u32(r);
        cls->num_fields  = read_u8(r);
        cls->num_methods = read_u16(r);

        cls->fields = TV_CALLOC(cls->num_fields, sizeof(tv_class_field_shape));
        if (!cls->fields && cls->num_fields > 0) return -1;

        for (uint8_t j = 0; j < cls->num_fields; j++) {
            cls->fields[j].local_field_id = read_u8(r);
            cls->fields[j].type.tag       = read_u8(r);
            cls->fields[j].type.sub       = read_u8(r);
            cls->fields[j].flags          = read_u8(r);
        }

        cls->methods = TV_CALLOC(cls->num_methods, sizeof(tv_class_method_entry));
        if (!cls->methods && cls->num_methods > 0) return -1;

        for (uint16_t j = 0; j < cls->num_methods; j++) {
            cls->methods[j].method_id  = read_u16(r);
            cls->methods[j].func_index = read_u16(r);
        }

        cls->method_name_bm_size = read_u16(r);
        if (cls->method_name_bm_size > 0) {
            cls->method_name_bm = (uint64_t*)TV_CALLOC(cls->method_name_bm_size, sizeof(uint64_t));
            if (!cls->method_name_bm) return -1;
            for (uint16_t j = 0; j < cls->method_name_bm_size; j++) {
                uint32_t lo = read_u32(r);
                uint32_t hi = read_u32(r);
                cls->method_name_bm[j] = ((uint64_t)hi << 32) | lo;
            }
        } else {
            cls->method_name_bm = NULL;
        }

        for (int j = 0; j < 4; j++) {
            uint32_t lo = read_u32(r);
            uint32_t hi = read_u32(r);
            cls->ptr_bitmap[j] = ((uint64_t)hi << 32) | lo;
        }

        if (tv_derive_class_shape(cls, i, prog->num_method_slots) != 0) return -1;
    }
    return 0;
}

int tv_derive_function_blob(tv_loaded_program* prog, tv_loaded_function* fn) {
    uint32_t total_words = fn->const_pool_slots + fn->code_size;
    fn->memory = TV_CALLOC(total_words, sizeof(uint32_t));
    prog->owns_fn_memory = 1;
    if (!fn->memory && total_words > 0) return -1;
    fn->base = fn->memory + fn->const_pool_slots;
    return 0;
}

uint8_t tv_derive_gc_map_bpe(uint8_t max_reg) {
    return (uint8_t)(((uint16_t)max_reg + 1 + 7) / 8);
}

uint8_t tv_derive_program_has_bnt(const tv_loaded_function* functions, uint16_t n) {
    for (uint16_t i = 0; i < n; i++) {
        if (functions[i].has_bnt) return 1;
    }
    return 0;
}

static int load_functions(tv_reader* r, tv_loaded_program* prog) {
    prog->functions = TV_CALLOC(prog->num_functions, sizeof(tv_loaded_function));
    if (!prog->functions && prog->num_functions > 0) return -1;

    for (uint16_t i = 0; i < prog->num_functions; i++) {
        tv_loaded_function* fn = &prog->functions[i];

        fn->name_index       = read_u16(r);
        fn->const_pool_slots = read_u16(r);
        fn->code_size        = read_u32(r);
        fn->num_params       = read_u8(r);
        fn->num_returns      = read_u8(r);
        fn->flags            = read_u8(r);
        fn->max_reg          = read_u8(r);

        fn->framesize = read_u32(r);
        if (fn->framesize < (uint32_t)fn->max_reg + 1 + TV_FRAME_LINK_SLOTS) {
            fprintf(stderr, "tvloader: func %u: framesize %u too small (must be >= max_reg + %d = %u)\n",
                    i, fn->framesize, 1 + TV_FRAME_LINK_SLOTS,
                    (uint32_t)fn->max_reg + 1 + TV_FRAME_LINK_SLOTS);
            return -1;
        }
        if (fn->framesize > TV_STACK_MAX) {
            fprintf(stderr, "tvloader: func %u: framesize %u exceeds stack limit %u\n",
                    i, fn->framesize, TV_STACK_MAX);
            return -1;
        }
        if (fn->num_params > fn->max_reg + 1) {
            fprintf(stderr, "tvloader: func %u: num_params %u exceeds register window (max_reg=%u)\n",
                    i, fn->num_params, fn->max_reg);
            return -1;
        }
        if (fn->num_returns > fn->max_reg + 1) {
            fprintf(stderr, "tvloader: func %u: num_returns %u exceeds register window (max_reg=%u)\n",
                    i, fn->num_returns, fn->max_reg);
            return -1;
        }

        if (tv_derive_function_blob(prog, fn) != 0) return -1;

        fn->gc_map_bpe   = 0;
        fn->gc_map_data  = NULL;
        fn->gc_map_count = read_u16(r);
        if (fn->gc_map_count > 0) {
            fn->gc_map_bpe = tv_derive_gc_map_bpe(fn->max_reg);
            size_t entry_size = sizeof(uint32_t) + fn->gc_map_bpe;
            size_t total_size = (size_t)fn->gc_map_count * entry_size;
            fn->gc_map_data = TV_MALLOC(total_size);
            if (!fn->gc_map_data) return -1;
            for (uint16_t j = 0; j < fn->gc_map_count; j++) {
                uint8_t* entry = fn->gc_map_data + j * entry_size;
                uint32_t pc_off = read_u32(r);
                memcpy(entry, &pc_off, sizeof(uint32_t));
                for (uint8_t b = 0; b < fn->gc_map_bpe; b++) {
                    entry[sizeof(uint32_t) + b] = read_u8(r);
                }
            }
        }

        fn->has_bnt = read_u8(r);

        fn->n_shape_descs   = 0;
        fn->shape_desc_data = NULL;

        {
            uint32_t* pool_dst = fn->base - fn->const_pool_slots;
            for (uint16_t j = 0; j < fn->const_pool_slots; j++)
                pool_dst[j] = read_u32(r);
        }

        for (uint32_t j = 0; j < fn->code_size; j++) {
            fn->base[j] = read_u32(r);
        }

        uint32_t tail_size = FRAME_STRIDE((uint32_t)fn->max_reg) + fn->num_params;
        if (fn->framesize < tail_size) {
            for (size_t pc = 0; pc < fn->code_size; pc++) {
                uint32_t word = fn->base[pc];
                uint8_t op = bc_op(word);
                if (op == TAILREC) {
                    fn->framesize = tail_size;
                    break;
                }
                if (op == MB_POST || op == ASK) pc += 1 + (bc_c(word) + 3) / 4;
                if (op == SHARED_SPAWN) pc++;
            }
        }
    }

    return 0;
}


static int load_shape_sets(tv_reader* r, tv_loaded_program* prog) {
    prog->num_shape_sets = read_u16(r);
    if (prog->num_shape_sets == 0) {
        prog->shape_sets = NULL;
        return 0;
    }
    prog->shape_sets = TV_CALLOC(prog->num_shape_sets, sizeof(tv_loaded_shape_set));
    if (!prog->shape_sets) return -1;
    for (uint16_t i = 0; i < prog->num_shape_sets; i++) {
        tv_loaded_shape_set* ss = &prog->shape_sets[i];
        ss->num_shapes = read_u16(r);
        if (ss->num_shapes == 0) {
            ss->class_uids = NULL;
            continue;
        }
        ss->class_uids = TV_CALLOC(ss->num_shapes, sizeof(uint32_t));
        if (!ss->class_uids) return -1;
        for (uint16_t j = 0; j < ss->num_shapes; j++) {
            ss->class_uids[j] = read_u32(r);
        }
    }
    return 0;
}

static int load_shape_descriptors(tv_reader* r, tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        tv_loaded_function* fn = &prog->functions[i];
        fn->n_shape_descs = read_u16(r);
        if (fn->n_shape_descs == 0) {
            fn->shape_desc_data = NULL;
            continue;
        }
        fn->shape_desc_data = TV_CALLOC(fn->n_shape_descs, sizeof(tv_shape_descriptor_entry));
        if (!fn->shape_desc_data) return -1;
        for (uint16_t j = 0; j < fn->n_shape_descs; j++) {
            tv_shape_descriptor_entry* e = &fn->shape_desc_data[j];
            e->pc_offset    = read_u32(r);
            e->shape_set_id = read_u16(r);
            e->flags        = read_u16(r);
            if (e->shape_set_id >= prog->num_shape_sets) {
                fprintf(stderr,
                    "tvloader: func %u shape descriptor %u: shape_set_id %u "
                    "out of range (%u sets in pool)\n",
                    i, j, e->shape_set_id, prog->num_shape_sets);
                return -1;
            }
        }
    }
    return 0;
}


const uint8_t* tv_gcmap_lookup(const tv_loaded_function* fn, uint32_t pc_offset) {
    if (!fn || fn->gc_map_count == 0 || !fn->gc_map_data) return NULL;

    size_t entry_size = sizeof(uint32_t) + fn->gc_map_bpe;
    uint16_t lo = 0, hi = fn->gc_map_count;

    while (lo < hi) {
        uint16_t mid = lo + (hi - lo) / 2;
        uint32_t mid_pc;
        memcpy(&mid_pc, fn->gc_map_data + mid * entry_size, sizeof(uint32_t));
        if (mid_pc < pc_offset) {
            lo = mid + 1;
        } else if (mid_pc > pc_offset) {
            hi = mid;
        } else {
            return fn->gc_map_data + mid * entry_size + sizeof(uint32_t);
        }
    }
    return NULL;
}


typedef struct ffi_bg_args {
    tv_loaded_program* prog;
    uint16_t*          lib_idx;
    uint8_t*           ordinal;
} ffi_bg_args;

/* Resolve every FFI entry against the host libraries and set prog->ffi_state. Shared by the
 * background loader thread and the compiler's synchronous builder path. Frees nothing. */
static void ffi_resolve_now(tv_loaded_program* prog, const uint16_t* lib_idx, const uint8_t* ordinal) {
    tv_ffi_state* ffi = tv_ffi_init();
    int has_unresolved = 0;
    for (uint16_t i = 0; ffi && i < prog->ffi_table_count; i++) {
        const char* lib_name = prog->strings[lib_idx[i]].data;
        int lib_id = tv_ffi_register(ffi, lib_name);
        tv_ffi_func fn = lib_id >= 0 ? tv_ffi_get(ffi, (uint16_t)lib_id, ordinal[i]) : NULL;
        if (!fn) {
            /* The bytecode carries the method name the program asked for, and
               the mismatch branch below already uses it. Naming it here too
               turns "string method 12" into the method a reader can act on --
               which matters most when a whole library is absent and this is the
               only thing that says which call will crash. */
            const char* name = prog->ffi_method_str_idx
                             ? prog->strings[prog->ffi_method_str_idx[i]].data : NULL;
            if (name && name[0])
                fprintf(stderr, "tvloader: FFI entry %u: failed to resolve %s.%s "
                                "(ordinal %u; will be NULL)\n",
                        i, lib_name, name, ordinal[i]);
            else
                fprintf(stderr, "tvloader: FFI entry %u: failed to resolve %s method %u "
                                "(will be NULL)\n", i, lib_name, ordinal[i]);
            has_unresolved = 1;
            continue;
        }
        const char* want = prog->ffi_method_str_idx ? prog->strings[prog->ffi_method_str_idx[i]].data : NULL;
        if (want && want[0]) {
            const char* got = tv_ffi_get_method_name(ffi, (uint16_t)lib_id, ordinal[i]);
            if (!got || strcmp(want, got) != 0) {
                fprintf(stderr, "tvloader: FFI entry %u: method name mismatch — bytecode '%s' vs plugin '%s' (%s ordinal %u; will be NULL)\n",
                        i, want, got ? got : "(null)", lib_name, ordinal[i]);
                has_unresolved = 1;
                continue;
            }
        }
        prog->ffi_table[i].fn = fn;
        prog->ffi_table[i].flags |= tv_ffi_get_method_flags(ffi, (uint16_t)lib_id, ordinal[i]);
    }
    if (has_unresolved)
        fprintf(stderr, "tvloader: warning: some FFI entries unresolved (will crash if called)\n");
    prog->ffi_state = ffi;
}

static void* ffi_bg_resolve(void* argp) {
    ffi_bg_args* a = (ffi_bg_args*)argp;
    ffi_resolve_now(a->prog, a->lib_idx, a->ordinal);
    TV_FREE(a->lib_idx);
    TV_FREE(a->ordinal);
    TV_FREE(a);
    return NULL;
}

void tv_resolve_ffi_sync(tv_loaded_program* prog, const uint16_t* lib_idx, const uint8_t* ordinal) {
    typev_env_init();   /* dynlib path resolution (the loader's caller does this before tv_load_buffer) */
    ffi_resolve_now(prog, lib_idx, ordinal);
}

void tvloader_join_ffi(tv_loaded_program* prog) {
    if (prog && prog->ffi_bg_active) {
        tv_thread_join(prog->ffi_bg_thread, NULL);
        prog->ffi_bg_active = 0;
    }
}

static int load_ffi_table(tv_reader* r, tv_loaded_program* prog) {
    if (prog->ffi_table_count == 0) {
        prog->ffi_table = NULL;
        return 0;
    }

    prog->ffi_table = TV_CALLOC(prog->ffi_table_count, sizeof(tv_ffi_entry));
    if (!prog->ffi_table) return -1;

    ffi_bg_args* a = TV_CALLOC(1, sizeof(ffi_bg_args));
    if (!a) return -1;
    a->prog    = prog;
    a->lib_idx = TV_MALLOC(prog->ffi_table_count * sizeof(uint16_t));
    a->ordinal = TV_MALLOC(prog->ffi_table_count * sizeof(uint8_t));
    if (!a->lib_idx || !a->ordinal) { TV_FREE(a->lib_idx); TV_FREE(a->ordinal); TV_FREE(a); return -1; }

    /* Retain the wire identity (lib string index + ordinal) on the program so a loaded
       program can be serialized back to a .tvbc; freed in tv_program_free. */
    prog->ffi_lib_str_idx = TV_MALLOC(prog->ffi_table_count * sizeof(uint16_t));
    prog->ffi_ordinal     = TV_MALLOC(prog->ffi_table_count * sizeof(uint8_t));
    prog->ffi_method_str_idx = TV_MALLOC(prog->ffi_table_count * sizeof(uint16_t));
    if (!prog->ffi_lib_str_idx || !prog->ffi_ordinal || !prog->ffi_method_str_idx) { TV_FREE(a->lib_idx); TV_FREE(a->ordinal); TV_FREE(a); return -1; }

    for (uint16_t i = 0; i < prog->ffi_table_count; i++) {
        uint16_t lib_name_str_idx    = read_u16(r);
        uint8_t  method_ordinal      = read_u8(r);
        uint8_t  flags               = read_u8(r);
        uint8_t  nargs               = read_u8(r);
        uint8_t  nrets               = read_u8(r);
        uint16_t method_name_str_idx = read_u16(r);

        if (lib_name_str_idx >= prog->num_strings || method_name_str_idx >= prog->num_strings) {
            fprintf(stderr, "tvloader: FFI entry %u: string index out of range (lib %u, method %u, %u strings)\n",
                    i, lib_name_str_idx, method_name_str_idx, prog->num_strings);
            TV_FREE(a->lib_idx); TV_FREE(a->ordinal); TV_FREE(a);
            return -1;
        }
        a->lib_idx[i] = lib_name_str_idx;
        a->ordinal[i] = method_ordinal;
        prog->ffi_lib_str_idx[i]    = lib_name_str_idx;
        prog->ffi_method_str_idx[i] = method_name_str_idx;
        prog->ffi_ordinal[i]        = method_ordinal;
        prog->ffi_table[i].fn        = NULL;
        prog->ffi_table[i].flags     = flags;
        prog->ffi_table[i].nargs     = nargs;
        prog->ffi_table[i].nrets     = nrets;
    }

    if (tv_thread_create(&prog->ffi_bg_thread, ffi_bg_resolve, a, 0) == 0) {
        prog->ffi_bg_active = 1;
    } else {
        ffi_bg_resolve(a);
    }
    return 0;
}


tv_loaded_program* tv_load_buffer(const uint8_t* data, size_t size) {
    tv_reader r;
    reader_init(&r, data, size);

    if (size < 26) {
        fprintf(stderr, "tvloader: file too small (%zu bytes)\n", size);
        return NULL;
    }

    uint32_t magic = read_u32(&r);
    if (magic != TVBC_MAGIC) {
        fprintf(stderr, "tvloader: bad magic 0x%08X (expected 0x%08X)\n",
                magic, TVBC_MAGIC);
        return NULL;
    }

    uint16_t version = read_u16(&r);
    if (version != TVBC_VERSION) {
        fprintf(stderr,
            "tvloader: binary uses TVBC v%u; this VM accepts exactly v%u "
            "(version epoch reset — recompile with current typec)\n",
            version, TVBC_VERSION);
        return NULL;
    }

    tv_loaded_program* prog = TV_CALLOC(1, sizeof(tv_loaded_program));
    if (!prog) {
        fprintf(stderr, "tvloader: out of memory\n");
        return NULL;
    }

    prog->version          = version;
    prog->flags            = read_u16(&r);
    prog->num_strings      = read_u16(&r);
    prog->num_globals      = read_u16(&r);
    prog->num_structs      = read_u16(&r);
    prog->num_classes      = read_u16(&r);
    prog->num_functions    = read_u16(&r);
    prog->entry_func_index = read_u16(&r);
    prog->num_method_slots = read_u16(&r);
    prog->num_method_names = read_u16(&r);
    prog->ffi_table_count  = read_u16(&r);

    if (load_strings(&r, prog) != 0)       goto fail;
    if (load_globals(&r, prog) != 0)       goto fail;
    if (load_struct_shapes(&r, prog) != 0) goto fail;
    if (load_class_shapes(&r, prog) != 0)  goto fail;
    if (load_functions(&r, prog) != 0)     goto fail;

    if (prog->entry_func_index >= prog->num_functions) {
        fprintf(stderr,
            "typev: entry_func_index %u out of range (%u functions)\n",
            prog->entry_func_index, prog->num_functions);
        goto fail;
    }

    prog->has_bnt = tv_derive_program_has_bnt(prog->functions, prog->num_functions);

    if (load_ffi_table(&r, prog) != 0)     goto fail;

    if (load_shape_sets(&r, prog) != 0)        goto fail;
    if (load_shape_descriptors(&r, prog) != 0) goto fail;

    return prog;

fail:
    tv_program_free(prog);
    return NULL;
}

tv_loaded_program* tv_load_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "tvloader: cannot open '%s'\n", path);
        return NULL;
    }

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    if (fsize <= 0) {
        fprintf(stderr, "tvloader: empty or invalid file '%s'\n", path);
        fclose(f);
        return NULL;
    }
    fseek(f, 0, SEEK_SET);

    uint8_t* buf = TV_MALLOC((size_t)fsize);
    if (!buf) {
        fprintf(stderr, "tvloader: out of memory reading '%s'\n", path);
        fclose(f);
        return NULL;
    }

    size_t nread = fread(buf, 1, (size_t)fsize, f);
    fclose(f);

    if (nread != (size_t)fsize) {
        fprintf(stderr, "tvloader: short read on '%s' (%zu of %ld bytes)\n",
                path, nread, fsize);
        TV_FREE(buf);
        return NULL;
    }

    tv_loaded_program* prog = tv_load_buffer(buf, nread);
    TV_FREE(buf);
    return prog;
}

/* The owner of a shared structure (SHARED_SPAWN): its arguments are the mailbox's receiver (r0)
 * and the thunk that builds its value (r1). It calls the thunk, serves the mailbox with the value
 * (SERVE and its JMP back) until it is closed, then returns the value. Two copies: the value a
 * pointer, or a scalar. The maps root the value and the body while a body runs. */
#define OWNER_MAX_REG 4u
static uint32_t owner_code[2][4];

static uint32_t owner_abc(uint32_t op, uint32_t a, uint32_t b, uint32_t c) {
    return (op & 0xFF) | ((a & 0xFF) << 8) | ((c & 0xFF) << 16) | ((b & 0xFF) << 24);
}
static uint32_t owner_ad(uint32_t op, uint32_t a, uint32_t d) {
    return (op & 0xFF) | ((a & 0xFF) << 8) | ((d & 0xFFFF) << 16);
}

int tv_program_add_owner_entries(tv_loaded_program* prog) {
    if (!prog || prog->owner_entry) return 0;
    uint32_t n = prog->num_functions;
    /* only a program that starts owners gets them: its function array is the loader's or the
     * compiler's, on the heap (a test may build a program around an array of its own) */
    int spawns = 0;
    for (uint32_t i = 0; i < n && !spawns; i++)
        for (uint32_t j = 0; j < prog->functions[i].code_size && !spawns; j++)
            if ((prog->functions[i].base[j] & 0xFF) == SHARED_SPAWN) spawns = 1;
    if (!spawns) return 0;
    if (n + 2 > 0xFFFF) return -1;
    tv_loaded_function* fns = TV_REALLOC(prog->functions, (n + 2) * sizeof(tv_loaded_function));
    if (!fns) return -1;
    prog->functions = fns;
    for (int v = 0; v < 2; v++) {
        int ptr = v == 0;
        uint32_t* code = owner_code[v];
        code[0] = owner_abc(FS_CALL_CL, 2, 1, 0);                         /* r2 = thunk() */
        code[1] = owner_abc(SERVE, 0, 2, 3);                              /* bodies on r2, body in r3 */
        code[2] = owner_ad(JMP, 4, BCBIAS_J - 2);                         /* back; A = status r4 */
        code[3] = owner_ad(FS_RET, 2, 1u | (ptr ? 0x8000u : 0u));        /* the value */
        tv_loaded_function* fn = &fns[n + v];
        memset(fn, 0, sizeof(*fn));
        fn->code_size  = 4;
        fn->num_params = 2;
        fn->num_returns = 1;
        fn->max_reg    = OWNER_MAX_REG;
        fn->framesize  = OWNER_MAX_REG + 2 + TV_FRAME_LINK_SLOTS;
        fn->memory     = NULL;                                            /* static code: nothing to free */
        fn->base       = code;
        fn->gc_map_bpe = 1;
        fn->gc_map_count = 2;
        fn->gc_map_data = TV_MALLOC(2 * (sizeof(uint32_t) + 1));
        if (!fn->gc_map_data) return -1;
        uint32_t pc0 = 0, pc1 = 1;
        memcpy(fn->gc_map_data, &pc0, 4);
        fn->gc_map_data[4] = 0;                                           /* the thunk's call: nothing */
        memcpy(fn->gc_map_data + 5, &pc1, 4);
        fn->gc_map_data[9] = (uint8_t)((ptr ? 1u << 2 : 0u) | 1u << 3);  /* SERVE: the value, the body */
    }
    prog->num_functions = (uint16_t)(n + 2);
    prog->owner_entry = (uint16_t)n;
    return 0;
}

void tv_program_free(tv_loaded_program* prog) {
    if (!prog) return;
    tvloader_join_ffi(prog);

    if (prog->strings) {
        for (uint16_t i = 0; i < prog->num_strings; i++) {
            TV_FREE(prog->strings[i].data);
        }
        TV_FREE(prog->strings);
    }
    tv_program_free_literals(prog);

    TV_FREE(prog->globals);

    if (prog->struct_shapes) {
        for (uint16_t i = 0; i < prog->num_structs; i++) {
            TV_FREE(prog->struct_shapes[i].fields);
            TV_FREE(prog->struct_shapes[i].cached_ptrbm);
            TV_FREE(prog->struct_shapes[i].cached_init_nullbm);
            TV_FREE(prog->struct_shapes[i].tmpl.image);
        }
        TV_FREE(prog->struct_shapes);
    }

    if (prog->class_shapes) {
        for (uint16_t i = 0; i < prog->num_classes; i++) {
            TV_FREE(prog->class_shapes[i].fields);
            TV_FREE(prog->class_shapes[i].methods);
            TV_FREE(prog->class_shapes[i].method_name_bm);
            TV_FREE(prog->class_shapes[i].cached_init_nullbm);
            TV_FREE(prog->class_shapes[i].tmpl.image);
            TV_FREE(prog->class_shapes[i].tmpl.full_image);
        }
        TV_FREE(prog->class_shapes);
    }

    if (prog->functions) {
        for (uint16_t i = 0; i < prog->num_functions; i++) {
            if (prog->owns_fn_memory) TV_FREE(prog->functions[i].memory);
            TV_FREE(prog->functions[i].gc_map_data);
            TV_FREE(prog->functions[i].shape_desc_data);
        }
        TV_FREE(prog->functions);
    }

    if (prog->shape_sets) {
        for (uint16_t i = 0; i < prog->num_shape_sets; i++) {
            TV_FREE(prog->shape_sets[i].class_uids);
        }
        TV_FREE(prog->shape_sets);
    }

    TV_FREE(prog->ffi_table);
    TV_FREE(prog->ffi_lib_str_idx);
    TV_FREE(prog->ffi_method_str_idx);
    TV_FREE(prog->ffi_ordinal);
    if (prog->ffi_state) {
        tv_ffi_free((tv_ffi_state*)prog->ffi_state);
    }

    TV_FREE(prog);
}

/* ---- serialization: tv_loaded_program -> TVBC image (inverse of tv_load_buffer) ------- */

typedef struct { unsigned char* p; size_t n, cap; } tv_wbuf;
/* The output buffer uses libc malloc/realloc/free (NOT the VM allocator): callers free it
 * with plain free(), matching the historical .tvbc-writer contract. */
static int wb_put(tv_wbuf* b, const void* d, size_t k) {
    if (b->n + k > b->cap) {
        size_t nc = (b->n + k) * 2 + 64;
        unsigned char* np = (unsigned char*)realloc(b->p, nc);
        if (!np) return -1;
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->n, d, k); b->n += k;
    return 0;
}
static int wb_u8(tv_wbuf* b, unsigned v)  { unsigned char t=(unsigned char)v; return wb_put(b,&t,1); }
static int wb_u16(tv_wbuf* b, unsigned v) { unsigned char t[2]={(unsigned char)v,(unsigned char)(v>>8)}; return wb_put(b,t,2); }
static int wb_u32(tv_wbuf* b, uint32_t v) { unsigned char t[4]={(unsigned char)v,(unsigned char)(v>>8),(unsigned char)(v>>16),(unsigned char)(v>>24)}; return wb_put(b,t,4); }

int tv_serialize_program(const tv_loaded_program* prog, unsigned char** out, size_t* out_size) {
    if (!prog || !out || !out_size) return -1;
    tv_wbuf b = { 0 };
    int rc = 0;
    #define W8(v)  do { if (wb_u8(&b,(v)))  { rc=-1; goto done; } } while (0)
    #define W16(v) do { if (wb_u16(&b,(v))) { rc=-1; goto done; } } while (0)
    #define W32(v) do { if (wb_u32(&b,(v))) { rc=-1; goto done; } } while (0)

    /* header (26 bytes) */
    W32(TVBC_MAGIC);
    W16(prog->version);
    W16(prog->flags);
    W16(prog->num_strings);
    W16(prog->num_globals);
    W16(prog->num_structs);
    W16(prog->num_classes);
    W16(prog->owner_entry ? prog->owner_entry : prog->num_functions);   /* the program's own functions */
    W16(prog->entry_func_index);
    W16(prog->num_method_slots);
    W16(prog->num_method_names);
    W16(prog->ffi_table_count);

    /* string pool */
    for (uint16_t i = 0; i < prog->num_strings; i++) {
        W32(prog->strings[i].length);
        if (prog->strings[i].length &&
            wb_put(&b, prog->strings[i].data, prog->strings[i].length)) { rc=-1; goto done; }
    }

    /* globals */
    for (uint16_t i = 0; i < prog->num_globals; i++) {
        W8(prog->globals[i].type.tag);
        W8(prog->globals[i].type.sub);
    }

    /* struct shapes */
    for (uint16_t i = 0; i < prog->num_structs; i++) {
        const tv_loaded_struct_shape* sh = &prog->struct_shapes[i];
        W16(sh->num_fields);
        for (uint16_t j = 0; j < sh->num_fields; j++) {
            W8(sh->fields[j].type.tag);
            W8(sh->fields[j].type.sub);
            W8(sh->fields[j].flags);
        }
    }

    /* class shapes */
    for (uint16_t i = 0; i < prog->num_classes; i++) {
        const tv_loaded_class_shape* c = &prog->class_shapes[i];
        W32(c->uid);
        W8(c->num_fields);
        W16(c->num_methods);
        for (uint8_t j = 0; j < c->num_fields; j++) {
            W8(c->fields[j].local_field_id);
            W8(c->fields[j].type.tag);
            W8(c->fields[j].type.sub);
            W8(c->fields[j].flags);
        }
        for (uint16_t j = 0; j < c->num_methods; j++) {
            W16(c->methods[j].method_id);
            W16(c->methods[j].func_index);
        }
        W16(c->method_name_bm_size);
        for (uint16_t j = 0; j < c->method_name_bm_size; j++) {
            W32((uint32_t)c->method_name_bm[j]);
            W32((uint32_t)(c->method_name_bm[j] >> 32));
        }
        for (int j = 0; j < 4; j++) {
            W32((uint32_t)c->ptr_bitmap[j]);
            W32((uint32_t)(c->ptr_bitmap[j] >> 32));
        }
    }

    /* functions */
    for (uint16_t i = 0; i < (prog->owner_entry ? prog->owner_entry : prog->num_functions); i++) {
        const tv_loaded_function* fn = &prog->functions[i];
        W16(fn->name_index);
        W16(fn->const_pool_slots);
        W32(fn->code_size);
        W8(fn->num_params);
        W8(fn->num_returns);
        W8(fn->flags);
        W8(fn->max_reg);
        W32(fn->framesize);
        W16(fn->gc_map_count);
        if (fn->gc_map_count > 0) {
            size_t entry_size = sizeof(uint32_t) + fn->gc_map_bpe;
            for (uint16_t j = 0; j < fn->gc_map_count; j++) {
                const uint8_t* e = fn->gc_map_data + (size_t)j * entry_size;
                uint32_t pc; memcpy(&pc, e, sizeof(uint32_t));
                W32(pc);
                for (uint8_t k = 0; k < fn->gc_map_bpe; k++) W8(e[sizeof(uint32_t) + k]);
            }
        }
        W8(fn->has_bnt);
        /* const pool: fn->memory[0..const_pool_slots-1] is already in file (reversed) order */
        for (uint16_t j = 0; j < fn->const_pool_slots; j++) W32(fn->memory[j]);
        for (uint32_t j = 0; j < fn->code_size; j++) W32(fn->base[j]);
    }

    /* FFI table */
    for (uint16_t i = 0; i < prog->ffi_table_count; i++) {
        W16(prog->ffi_lib_str_idx[i]);
        W8(prog->ffi_ordinal[i]);
        W8(0);                          /* flags: resolved at load time */
        W8(prog->ffi_table[i].nargs);
        W8(prog->ffi_table[i].nrets);
        W16(prog->ffi_method_str_idx[i]);   /* method name string index */
    }

    /* shape-sets pool + per-function shape descriptors */
    W16(prog->num_shape_sets);
    for (uint16_t i = 0; i < prog->num_shape_sets; i++) {
        W16(prog->shape_sets[i].num_shapes);
        for (uint16_t j = 0; j < prog->shape_sets[i].num_shapes; j++)
            W32(prog->shape_sets[i].class_uids[j]);
    }
    for (uint16_t i = 0; i < (prog->owner_entry ? prog->owner_entry : prog->num_functions); i++) {
        const tv_loaded_function* fn = &prog->functions[i];
        W16(fn->n_shape_descs);
        for (uint16_t j = 0; j < fn->n_shape_descs; j++) {
            W32(fn->shape_desc_data[j].pc_offset);
            W16(fn->shape_desc_data[j].shape_set_id);
            W16(fn->shape_desc_data[j].flags);
        }
    }

    #undef W8
    #undef W16
    #undef W32
done:
    if (rc != 0) { free(b.p); return rc; }
    *out = b.p;
    *out_size = b.n;
    return 0;
}
