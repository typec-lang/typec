
#ifndef TV_LOADER_H
#define TV_LOADER_H

#include <stdint.h>
#include "tv_thread.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TVBC_MAGIC   0x54564243

#define TVBC_VERSION 6   /* 6: PROC_START carries bit 4 and PROC_GET_RET_PTR a C operand (a result that needs no walk); 5: struct fields sit in declaration order, the file carries no field slots; older files are refused */

#define TV_TAG_SCALAR  0
#define TV_TAG_PTR     1
/* a pointer field's sub: the compiler's pointer kinds in order (tc_ir.h TC_IRP_*, tvdisasm.c ptr_sub_name) */
#define TV_PTR_SUB_STRUCT 0
#define TV_PTR_SUB_STRING 5
#define TV_TAG_VOID    2

#define FIELD_FLAG_NULLABLE  0x01

#define TV_FUNC_COROUTINE 0x01
/* a `when` expression body: its last upvalue is the asker's reply token, which an owner that ends
 * reads to fail the asker (tv_mailbox.c, tv_mb_owner_end) */
#define TV_FUNC_ASK_BODY  0x02


typedef struct tv_loaded_string {
    uint32_t length;
    char*    data;
} tv_loaded_string;

typedef struct tv_type_tag {
    uint8_t tag;
    uint8_t sub;
} tv_type_tag;

typedef struct tv_loaded_global {
    tv_type_tag type;
} tv_loaded_global;

typedef struct tv_struct_field_shape {
    tv_type_tag type;
    uint8_t    flags;
} tv_struct_field_shape;

typedef struct tv_struct_template {
    size_t   total_size;
    size_t   copy_size;
    size_t   data_offset;
    uint8_t* image;
} tv_struct_template;

typedef struct tv_loaded_struct_shape {
    uint16_t              num_fields;
    uint16_t              data_size;
    tv_struct_field_shape* fields;

    uint8_t*  cached_ptrbm;
    uint16_t  ptrbm_bytes;

    uint8_t*  cached_init_nullbm;
    uint16_t  nullbm_bytes;

    tv_struct_template tmpl;
} tv_loaded_struct_shape;

typedef struct tv_class_field_shape {
    uint8_t    local_field_id;
    tv_type_tag type;
    uint8_t    flags;
} tv_class_field_shape;

typedef struct tv_class_method_entry {
    uint16_t method_id;
    uint16_t func_index;
} tv_class_method_entry;

typedef struct tv_class_template {
    size_t   total_size;
    size_t   copy_size;
    size_t   gmethods_offset;
    size_t   method_name_bm_offset;
    size_t   foffset_offset;
    size_t   data_offset;
    uint8_t* image;
    uint8_t* full_image;
    uint32_t full_cells;
} tv_class_template;

#define TV_CLASS_FULLIMG_CAP 512

typedef struct tv_loaded_class_shape {
    uint32_t               uid;
    uint8_t                num_fields;
    uint16_t               num_methods;
    tv_class_field_shape*  fields;
    tv_class_method_entry* methods;
    uint16_t               method_name_bm_size;
    uint64_t*              method_name_bm;
    uint64_t               ptr_bitmap[4];

    uint8_t*  cached_init_nullbm;
    uint16_t  nullbm_bytes;

    tv_class_template      tmpl;
} tv_loaded_class_shape;

typedef struct tv_loaded_function {
    uint16_t  name_index;
    uint16_t  const_pool_slots;
    uint32_t  code_size;
    uint8_t   num_params;
    uint8_t   num_returns;
    uint8_t   flags;
    uint8_t   max_reg;
    uint32_t  framesize;

    uint32_t* memory;
    uint32_t* base;

    uint16_t  gc_map_count;
    uint8_t   gc_map_bpe;
    uint8_t*  gc_map_data;

    uint8_t   has_bnt;

    uint16_t                          n_shape_descs;
    struct tv_shape_descriptor_entry* shape_desc_data;
} tv_loaded_function;

#define TV_FN_KBASE(prog, fn) ((fn)->base)

struct tv_loaded_program;

#define TV_KBASE_FOR_CODE(prog, addr) ((uint32_t*)(addr))

#define TV_SHAPE_DESC_MONO   0x01u
#define TV_SHAPE_DESC_OLIGO  0x02u
#define TV_SHAPE_DESC_POLY   0x04u

typedef struct tv_loaded_shape_set {
    uint16_t   num_shapes;
    uint32_t*  class_uids;
} tv_loaded_shape_set;

typedef struct tv_shape_descriptor_entry {
    uint32_t  pc_offset;
    uint16_t  shape_set_id;
    uint16_t  flags;
} tv_shape_descriptor_entry;

const uint8_t* tv_gcmap_lookup(const tv_loaded_function* fn, uint32_t pc_offset);


struct tv_core;
union tv_reg;

typedef struct tv_ffi_entry {
    void (*fn)(struct tv_core*, union tv_reg*);
    uint8_t     flags;
    uint8_t     nargs;
    uint8_t     nrets;
    uint8_t     _pad[5];
    void*       _reserved[2];
} tv_ffi_entry;
_Static_assert(sizeof(tv_ffi_entry) == 32, "ASM FFI_CALL_D indexes ffi_table with lsl #5");


typedef struct tv_loaded_program {
    uint16_t version;
    uint16_t flags;

    uint16_t           num_strings;
    tv_loaded_string*  strings;
    /* One permanent tv_string per entry of `strings`, plus the empty string.
     * They live outside every collector's cage, so every process reads the
     * same object and no collector marks, sweeps or pins it. */
    struct tv_string** literals;
    struct tv_string*  empty_literal;

    uint16_t           num_globals;
    uint16_t           n_ptr_globals;
    tv_loaded_global*  globals;

    uint16_t                num_structs;
    tv_loaded_struct_shape* struct_shapes;

    uint16_t                num_classes;
    tv_loaded_class_shape*  class_shapes;

    uint16_t             num_functions;
    tv_loaded_function*  functions;
    /* the owner's entry the VM adds (tv_program_add_owner_entries): this index for a value that is a
     * pointer, the next for a scalar; 0 until added. The functions before it are the program's own. */
    uint16_t             owner_entry;

    uint16_t entry_func_index;

    uint16_t num_method_slots;

    uint16_t num_method_names;

    tv_ffi_entry*  ffi_table;
    uint16_t       ffi_table_count;

    /* Per-entry wire fields (lib-name string index, method ordinal), retained so the
     * structure can be serialized back to a .tvbc. Populated by the compiler's direct
     * builder; NULL for programs read by tv_load_buffer (which serializes nothing). */
    uint16_t*      ffi_lib_str_idx;
    uint16_t*      ffi_method_str_idx;
    uint8_t*       ffi_ordinal;

    void*          ffi_state;

    tv_thread_t    ffi_bg_thread;
    uint8_t        ffi_bg_active;

    uint8_t        has_bnt;

    uint16_t                num_shape_sets;
    tv_loaded_shape_set*    shape_sets;
    uint8_t              owns_fn_memory;
} tv_loaded_program;


void tvloader_join_ffi(tv_loaded_program* prog);

/* Synchronously resolve prog->ffi_table[*] from (lib string index, ordinal) arrays and set
 * prog->ffi_state. No background thread (ffi_bg_active stays 0), so tvloader_join_ffi is a
 * no-op. Used by the compiler's direct structure builder. */
void tv_resolve_ffi_sync(tv_loaded_program* prog, const uint16_t* lib_idx, const uint8_t* ordinal);

/* Serialize a loaded program back into a TVBC image (the inverse of tv_load_buffer). On
 * success *out is a malloc'd buffer of *out_size bytes (caller frees). Returns 0 on success. */
int tv_serialize_program(const tv_loaded_program* prog, unsigned char** out, size_t* out_size);

tv_loaded_program* tv_load_file(const char* path);

tv_loaded_program* tv_load_buffer(const uint8_t* data, size_t size);

void tv_program_free(tv_loaded_program* prog);
/* Add the owner's entry functions, once: the process SHARED_SPAWN starts (vm_asm.c) */
int tv_program_add_owner_entries(tv_loaded_program* prog);
/* The literal table: built by the loader, or on first core init for a program
 * assembled by hand (tests). Free is part of tv_program_free. */
int  tv_program_build_literals(tv_loaded_program* prog);
void tv_program_free_literals(tv_loaded_program* prog);
/* Whether p is one of the program's permanent literals (a crash-path check). */
int  tv_program_is_literal(const tv_loaded_program* prog, const void* p);


int tv_derive_globals_ptr_count(tv_loaded_program* prog);

int tv_derive_struct_shape(tv_loaded_struct_shape* shape, uint16_t shape_id);

int tv_derive_class_shape(tv_loaded_class_shape* cls, uint16_t class_id,
                          uint16_t num_method_slots);

int tv_derive_function_blob(tv_loaded_program* prog, tv_loaded_function* fn);

uint8_t tv_derive_gc_map_bpe(uint8_t max_reg);

uint8_t tv_derive_program_has_bnt(const tv_loaded_function* functions, uint16_t n);

#ifdef __cplusplus
}
#endif

#endif
