#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "env/process_env.h"
#include "tv_share_san.h"
#include "tv_guard_num.h"
#include "tv_compat.h"
#include "vm_asm.h"

/* This file is two files in one: the assembler tail, which owns the DynASM
 * globals and the machine-code entry, and ~1,960 lines of helpers the C
 * interpreter calls through 21 entry points. TV_ENABLE_JIT gates only the
 * first; dropping the whole file would fail the link. The CMake option of the
 * same name sets it to 0; every supported platform, Windows included, builds
 * the backend by default. */
#ifndef TV_ENABLE_JIT
#define TV_ENABLE_JIT 1
#endif

#include "tv_malloc.h"
#include "typev.h"
#include "tvbc.h"
#include "tv_process.h"
#include "tv_runtime.h"
#include "tv_io_pool.h"
#include "tv_io_platform.h"
#include "tv_adopt.h"
#include "tcffi/tvffi.h"
#include "tcffi/tvffi_desc.h"
#include "tcffi/tvffi_host.h"

_Static_assert(TV_ERR_STACK_OVERFLOW == 5,
               "both .dasc backends store this literal into tv_process.error_code "
               "at ->vm_exit_stack_overflow");
_Static_assert(TV_ERR_STACK_OVF == -2,
               "both .dasc backends compare tv_regfile_grow's result against this "
               "literal at each of their three grow-failure sites");
#include "tv_utf8.h"
#include "tv_channel.h"
#include "tv_export.h"
#include "tv_scheduler.h"
#include "tv_kill.h"
#include "tv_str_ops.h"
#include "tv_str_intern_inline.h"
#include "tvobj.h"
#include "dispatch.h"
#include "vendor/yy.h"
#include <inttypes.h>
#include <math.h>
#include <errno.h>
#if TV_ENABLE_JIT
extern void** tv_dynasm_build(void);
#endif

_Static_assert(offsetof(tv_string, len)  == 8,  "DynASM hardcodes tv_string.len at offset 8");
_Static_assert(offsetof(tv_string, data) == 24, "DynASM hardcodes tv_string.data at offset 24");

_Static_assert(offsetof(tv_closure, ups)        == 8,  "DynASM hardcodes tv_closure.ups at offset 8");
_Static_assert(offsetof(tv_closure, func_index) == 32, "DynASM hardcodes tv_closure.func_index at offset 32");
_Static_assert(offsetof(tv_closure, envsize)    == 34, "DynASM hardcodes tv_closure.envsize at offset 34");
_Static_assert(offsetof(tv_closure, envcounter) == 35, "DynASM hardcodes tv_closure.envcounter at offset 35");
_Static_assert(offsetof(tv_closure, offset)     == 36, "DynASM hardcodes tv_closure.offset at offset 36");

_Static_assert(offsetof(tv_coroutine, regfile.regs) == 16, "DynASM hardcodes tv_coroutine.regfile.regs at offset 16");
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

#if TV_ENABLE_JIT
#if defined(__x86_64__) || defined(_M_X64)
#include "vm_x86_64_globals.h"
#elif defined(__aarch64__) || defined(_M_ARM64)
#include "vm_arm64_globals.h"
#else
#error "Unsupported architecture for DynASM interpreter"
#endif

typedef int (*tv_vm_entry_fn)(tv_core* core, uint32_t* pc, void** dispatch_table);
static tv_vm_entry_fn vm_entry_fn = NULL;
#endif /* TV_ENABLE_JIT */




extern int tv_safepoint_slow(tv_core* core);

#ifdef TV_ASM_COUNTERS
static bool asm_diag_enabled;
static _Atomic uint64_t fallback_total_count;
static _Atomic uint64_t fallback_ffi_call_count;
static _Atomic uint64_t fallback_default_count;
static _Atomic uint64_t fallback_by_op[256];

static void tv_asm_dump_diag(void) {
    fprintf(stderr, "[ASM_DIAG] fallback total=%llu FFI_CALL=%llu default=%llu\n",
            (unsigned long long)fallback_total_count,
            (unsigned long long)fallback_ffi_call_count,
            (unsigned long long)fallback_default_count);
    /* Every opcode the assembler hands to this file's switch, most frequent first.
     * The counters are read into a copy: the dump runs at the end of every
     * process run, so the totals must survive it. */
    uint64_t snap[256];
    for (int op = 0; op < 256; op++)
        snap[op] = atomic_load_explicit(&fallback_by_op[op], memory_order_relaxed);
    for (int n = 0; n < 16; n++) {
        int best = -1; uint64_t bc = 0;
        for (int op = 0; op < 256; op++)
            if (snap[op] > bc) { bc = snap[op]; best = op; }
        if (best < 0 || bc == 0) break;
        fprintf(stderr, "[ASM_DIAG]   op %3d: %llu\n", best, (unsigned long long)bc);
        snap[best] = 0;
    }
}
#endif


static void* struct_from_shape(tv_struct* s, const tv_loaded_struct_shape* shape) {
    const tv_struct_template* tmpl = &shape->tmpl;
    if (!s) return NULL;
    memcpy((uint8_t*)s + sizeof(tv_obj_header),
           (uint8_t*)tmpl->image + sizeof(tv_obj_header),
           tmpl->copy_size - sizeof(tv_obj_header));
    s->data = (uint64_t*)((uint8_t*)s + tmpl->data_offset);
    memset(s->data, 0, tmpl->total_size - tmpl->data_offset);
    if (shape->nullbm_bytes)
        memcpy(tv_struct_nullbm(s), shape->cached_init_nullbm, shape->nullbm_bytes);
    return s;
}

/* The first shape with these field kinds and no nullable basic field: the VM cannot tell such
 * shapes apart. */
tv_struct* tv_ffi_struct_new(tv_core* core, uint32_t nfields, const uint8_t* kinds) {
    tv_loaded_program* prog = core->program;
    for (uint32_t id = 0; id < prog->num_structs; id++) {
        const tv_loaded_struct_shape* shape = &prog->struct_shapes[id];
        if (shape->num_fields != nfields) continue;
        uint32_t i = 0;
        for (; i < nfields; i++) {
            const tv_struct_field_shape* f = &shape->fields[i];
            uint8_t kind = f->type.tag != TV_TAG_PTR ? TVFFI_FIELD_VALUE
                         : f->type.sub == TV_PTR_SUB_STRING ? TVFFI_FIELD_STRING : TVFFI_FIELD_REF;
            if (kind != kinds[i] || (f->flags & FIELD_FLAG_NULLABLE)) break;
        }
        if (i < nfields) continue;
        const tv_struct_template* tmpl = &shape->tmpl;
        int type = ((tv_struct*)tmpl->image)->header.type;
        return struct_from_shape((tv_struct*)tv_gc_alloc_nogc(core->gc, tmpl->total_size, type), shape);
    }
    return NULL;
}

void* tv_asm_struct_alloc(tv_gc* gc, tv_loaded_program* prog,
                          uint32_t shape_id) {
    if (shape_id < prog->num_structs) {
        tv_struct_template* tmpl = &prog->struct_shapes[shape_id].tmpl;
        int struct_type = ((tv_struct*)tmpl->image)->header.type;
        return struct_from_shape((tv_struct*)tv_gc_alloc(gc, tmpl->total_size, struct_type),
                                 &prog->struct_shapes[shape_id]);
    } else {
        tv_struct* s = (tv_struct*)tv_gc_calloc(gc, sizeof(tv_struct), TV_OBJ_STRUCT);
        if (!s) return NULL;
        s->shape_id = (uint16_t)shape_id;
        return s;
    }
}

typedef struct { uint64_t a, b; } tv_cell16;
static inline void tv_copy_cells(void* dst, const void* srcv, uint32_t cells) {
    tv_cell16* d = (tv_cell16*)dst;
    const tv_cell16* s = (const tv_cell16*)srcv;
    switch (cells) {
    case 16: d[15] = s[15];
    case 15: d[14] = s[14];
    case 14: d[13] = s[13];
    case 13: d[12] = s[12];
    case 12: d[11] = s[11];
    case 11: d[10] = s[10];
    case 10: d[9] = s[9];
    case 9: d[8] = s[8];
    case 8: d[7] = s[7];
    case 7: d[6] = s[6];
    case 6: d[5] = s[5];
    case 5: d[4] = s[4];
    case 4: d[3] = s[3];
    case 3: d[2] = s[2];
    case 2: d[1] = s[1];
    case 1: d[0] = s[0]; break;
    case 0: break;
    default: memcpy(d, s, (size_t)cells * 16); break;
    }
}

void* tv_asm_class_alloc(tv_gc* gc, tv_loaded_program* prog,
                         uint32_t shape_id) {
    tv_class* cls;
    if (shape_id < prog->num_classes) {
        tv_class_template* tmpl = &prog->class_shapes[shape_id].tmpl;
        int class_type = ((tv_class*)tmpl->image)->header.type;
        cls = (tv_class*)tv_gc_alloc(gc, tmpl->total_size, class_type);
        if (!cls) return NULL;

        if (tmpl->full_image) {
            tv_obj_header hdr = cls->header;
            tv_copy_cells(cls, tmpl->full_image, tmpl->full_cells);
            cls->header = hdr;
            if (tmpl->gmethods_offset)
                cls->gmethods = (uint32_t*)((uint8_t*)cls + tmpl->gmethods_offset);
            if (tmpl->method_name_bm_offset)
                cls->method_name_bm = (uint64_t*)((uint8_t*)cls + tmpl->method_name_bm_offset);
            if (tmpl->foffset_offset)
                cls->foffset = (uint16_t*)((uint8_t*)cls + tmpl->foffset_offset);
            if (tmpl->data_offset)
                cls->data = (uint8_t*)cls + tmpl->data_offset;
            return cls;
        }
        memcpy((uint8_t*)cls + sizeof(tv_obj_header),
               (uint8_t*)tmpl->image + sizeof(tv_obj_header),
               tmpl->copy_size - sizeof(tv_obj_header));
        if (tmpl->gmethods_offset)
            cls->gmethods = (uint32_t*)((uint8_t*)cls + tmpl->gmethods_offset);
        if (tmpl->method_name_bm_offset)
            cls->method_name_bm = (uint64_t*)((uint8_t*)cls + tmpl->method_name_bm_offset);
        if (tmpl->foffset_offset)
            cls->foffset = (uint16_t*)((uint8_t*)cls + tmpl->foffset_offset);
        if (tmpl->data_offset) {
            cls->data = (uint8_t*)cls + tmpl->data_offset;
            memset(cls->data, 0, tmpl->total_size - tmpl->data_offset);
            tv_loaded_class_shape* cls_shape = &prog->class_shapes[shape_id];
            if (cls_shape->nullbm_bytes) {
                memcpy(tv_class_nullbm(cls),
                       cls_shape->cached_init_nullbm,
                       cls_shape->nullbm_bytes);
            }
        }
    } else {
        cls = (tv_class*)tv_gc_calloc(gc, sizeof(tv_class), TV_OBJ_CLASS);
        if (!cls) return NULL;
    }
    return cls;
}

void* tv_asm_arr_alloc(tv_gc* gc, uint64_t len, uint8_t c) {
    uint8_t isptr    = c & 1;
    uint8_t esize    = (c >> 1) & 0x3F;
    uint8_t nullable = (c >> 7) & 1;
    int arr_type = TV_OBJ_ARRAY + isptr;
    size_t data_size = len * esize;
    size_t nullbm_bytes = nullable ? TV_ARR_NB_BYTES(len) : 0;
    size_t total = sizeof(tv_array) + data_size + nullbm_bytes;
    int embed = (data_size > 0 && data_size <= TV_ARRAY_EMBED_MAX_DATA
                 && total <= tv_gc_max_arena_alloc(gc));
    size_t hdr_size = embed ? total : sizeof(tv_array);
    tv_array* arr = (tv_array*)tv_gc_alloc(gc, hdr_size, arr_type);
    if (!arr) return NULL;
    arr->header.type = arr_type;
    arr->len = len;
    arr->cap = len;
    arr->esize = esize;
    arr->ext_flags = nullable ? TV_ARRAY_EXT_NULLABLE : 0;
    arr->isptr = isptr;
    arr->nullbm = NULL;
    if (len > 0) {
        if (embed) {
            arr->data = (uint8_t*)(arr + 1);
            memset(arr->data, 0, data_size + nullbm_bytes);
            if (nullable) {
                tv_array_embed_nullbm(arr, data_size);
            }
        } else {
            arr->data = (uint8_t*)tv_arr_data_zalloc(gc, data_size);
            if (TV_UNLIKELY(!arr->data)) return NULL;
            if (nullable) {
                arr->nullbm = TV_CALLOC(1, nullbm_bytes);
                if (TV_UNLIKELY(!arr->nullbm)) {
                    tv_arr_data_free(gc, arr->data, data_size);
                    arr->data = NULL;
                    return NULL;
                }
            }
            if (TV_UNLIKELY(!tvgc_register_finalizer(gc, arr))) {
                tv_arr_data_free(gc, arr->data, data_size);
                arr->data = NULL;
                TV_FREE(arr->nullbm);
                arr->nullbm = NULL;
                return NULL;
            }
        }
    } else {
        arr->data = NULL;
    }
    return arr;
}

int tv_asm_arr_extend(tv_core* core, uint64_t* arr_reg_ptr, uint64_t new_len) {
    tv_array* arr = (tv_array*)(uintptr_t)*arr_reg_ptr;
    if (TV_UNLIKELY(!arr)) { tv_set_null_deref_error(core, NULL); return -1; }
    if (new_len == arr->len) return 0;
    if (TV_UNLIKELY(tvgc_hdr_load(arr) & TVGC_SHARED_BIT)) tv_guard_shape(core, arr, "an array (resize)", NULL);
    if (new_len > arr->len) {
        if (arr->esize == 0 || new_len > SIZE_MAX / arr->esize) return -1;
        size_t new_size = new_len * arr->esize;
        int was_embedded = tv_array_data_is_embedded(arr);
        uint8_t* new_data = (uint8_t*)tv_arr_data_alloc(core->gc, new_size);
        if (!new_data) return -1;
        uint8_t* new_nullbm = NULL;
        if (arr->ext_flags & TV_ARRAY_EXT_NULLABLE) {
            new_nullbm = TV_CALLOC(1, TV_ARR_NB_BYTES(new_len));
            if (!new_nullbm) {
                tv_arr_data_free(core->gc, new_data, new_size);
                return -1;
            }
            if (arr->nullbm)
                tv_arr_nb_copy(new_nullbm, arr->nullbm, arr->len);
            tv_arr_nb_set_range(new_nullbm, arr->len, new_len);
        }
        if (arr->data) {
            memcpy(new_data, arr->data, arr->len * arr->esize);
            if (!was_embedded)
                tv_array_data_release(core->gc, arr);
        }
        memset(new_data + arr->len * arr->esize, 0, (new_len - arr->len) * arr->esize);
        if ((was_embedded || arr->data == NULL) &&
            TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr))) {
            tv_arr_data_free(core->gc, new_data, new_size);
            TV_FREE(new_nullbm);
            return -1;
        }
        if (arr->nullbm && !was_embedded)
            TV_FREE(arr->nullbm);
        arr->data = new_data;
        arr->len = new_len;
        arr->cap = new_len;
        if (new_nullbm) arr->nullbm = new_nullbm;
        *arr_reg_ptr = (uint64_t)(uintptr_t)arr;
    } else {
        arr->len = new_len;
    }
    return 0;
}

void* tv_asm_arr_slice(tv_core* core, tv_array* src, uint64_t start, uint64_t end) {
    if (TV_UNLIKELY(!src)) { tv_set_null_deref_error(core, NULL); return NULL; }
    if (end > src->len) end = src->len;
    if (start > end) start = end;
    uint64_t new_len = end - start;
    int slice_type = tvgc_hdr_load(src) & TVGC_TYPE_MASK;
    size_t slice_data = new_len * src->esize;
    size_t nullbm_bytes = (src->ext_flags & TV_ARRAY_EXT_NULLABLE)
                              ? TV_ARR_NB_BYTES(new_len) : 0;
    size_t slice_total = sizeof(tv_array) + slice_data + nullbm_bytes;
    int slice_embed = (slice_data > 0 && slice_data <= TV_ARRAY_EMBED_MAX_DATA
                       && slice_total <= tv_gc_max_arena_alloc(core->gc));
    tv_array* arr = (tv_array*)tv_gc_alloc(core->gc,
                        slice_embed ? slice_total : sizeof(tv_array), slice_type);
    if (!arr) return NULL;
    arr->header.type = slice_type;
    arr->len = new_len;
    arr->cap = new_len;
    arr->esize = src->esize;
    arr->ext_flags = src->ext_flags & TV_ARRAY_EXT_NULLABLE;
    arr->nullbm = NULL;
    arr->isptr = src->isptr;
    if (new_len > 0) {
        if (slice_embed) {
            arr->data = (uint8_t*)(arr + 1);
        } else {
            arr->data = (uint8_t*)tv_arr_data_alloc(core->gc, slice_data);
            if (TV_UNLIKELY(!arr->data)) return NULL;
            if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr))) {
                tv_arr_data_free(core->gc, arr->data, slice_data);
                arr->data = NULL;
                return NULL;
            }
        }
        memcpy(arr->data, src->data + start * src->esize, slice_data);
        if (nullbm_bytes) {
            if (slice_embed) {
                tv_array_embed_nullbm(arr, slice_data);
            } else {
                arr->nullbm = TV_CALLOC(1, nullbm_bytes);
                if (!arr->nullbm) return NULL;
            }
            memset(arr->nullbm, 0, nullbm_bytes);
            if (src->nullbm)
                tv_arr_nb_copy_range(arr->nullbm, 0, src->nullbm, start, new_len);
        }
        if (arr->isptr)
            tv_gc_write_barrier_ptr(core->gc, arr, NULL);
    } else {
        arr->data = NULL;
    }
    return arr;
}

int tv_asm_arr_extend_from(tv_core* core, tv_array* dest, tv_array* src, uint64_t start) {
    if (TV_UNLIKELY(!dest || !src)) { tv_set_null_deref_error(core, NULL); return -1; }
    if (src->len > 0) {
        if (start > dest->len || src->len > dest->len - start) return -1;
        if (TV_UNLIKELY(tvgc_hdr_load(dest) & TVGC_SHARED_BIT) && dest->isptr) tv_guard_shape(core, dest, "an array (copyFrom)", NULL);
        memcpy(dest->data + start * dest->esize, src->data, src->len * src->esize);
        if (dest->isptr) {
            void** ep = (void**)(dest->data + start * dest->esize);
            for (uint64_t i = 0; i < src->len; i++)
                if (ep[i]) tv_gc_write_barrier_ptr(core->gc, dest, ep[i]);
        }
        if (dest->nullbm) {
            if (src->nullbm)
                tv_arr_nb_copy_range(dest->nullbm, start, src->nullbm, 0, src->len);
            else
                for (uint64_t i = 0; i < src->len; i++)
                    TV_ARR_NB_CLR(dest, start + i);
        }
    }
    return 0;
}

int tv_asm_arr_extend_v(tv_core* core, uint64_t* arr_reg_ptr, uint64_t new_len,
                        tv_reg init) {
    tv_array* arr = (tv_array*)(uintptr_t)*arr_reg_ptr;
    if (TV_UNLIKELY(!arr)) { tv_set_null_deref_error(core, NULL); return -1; }
    uint64_t old_len = arr->len;
    if (tv_asm_arr_extend(core, arr_reg_ptr, new_len) != 0) return -1;
    arr = (tv_array*)(uintptr_t)*arr_reg_ptr;
    if (new_len <= old_len) return 0;

    if (!arr->isptr) {
        uint8_t* base = arr->data;
        switch (arr->esize) {
        case 8: { uint64_t v = init.u64;
                  uint64_t* p = (uint64_t*)base;
                  for (uint64_t i = old_len; i < new_len; i++) p[i] = v; break; }
        case 4: { uint32_t v = (uint32_t)init.u64;
                  uint32_t* p = (uint32_t*)base;
                  for (uint64_t i = old_len; i < new_len; i++) p[i] = v; break; }
        case 2: { uint16_t v = (uint16_t)init.u64;
                  uint16_t* p = (uint16_t*)base;
                  for (uint64_t i = old_len; i < new_len; i++) p[i] = v; break; }
        case 1: { uint8_t v = (uint8_t)init.u64;
                  for (uint64_t i = old_len; i < new_len; i++) base[i] = v; break; }
        default: return -1;
        }
        if (arr->nullbm) {
            for (uint64_t i = old_len; i < new_len; i++) TV_ARR_NB_CLR(arr, i);
        }
        return 0;
    }

    void* fill = (void*)(uintptr_t)init.ptr;
    if (!fill) return 0;
    uintptr_t* slots = (uintptr_t*)arr->data;
    for (uint64_t i = old_len; i < new_len; i++) slots[i] = (uintptr_t)fill;
    tv_gc_write_barrier_ptr(core->gc, arr, fill);
    return 0;
}

/* An empty closure for `func_idx` with room for `env_size` upvalues. With `nogc` the allocation
 * never starts a collection, for a caller that is not the heap's own process (a channel
 * delivery building a closure in a parked receiver's heap). */
void* tv_asm_closure_alloc_raw(tv_gc* gc, tv_loaded_program* prog, uint32_t func_idx,
                               uint8_t env_size, uint8_t offset, int nogc) {
    if (func_idx >= prog->num_functions) return NULL;
    tv_loaded_function* fn = &prog->functions[func_idx];
    size_t env_cap = env_size > 0 ? env_size : 1;
    size_t ptrf_size = (env_cap + 7) / 8;
    size_t upbm_size = (env_cap + 7) / 8;
    size_t alloc_size = sizeof(tv_closure) + env_cap * sizeof(tv_reg) + ptrf_size + upbm_size;
    tv_closure* cl = nogc ? (tv_closure*)tv_gc_alloc_nogc(gc, alloc_size, TV_OBJ_CLOSURE)
                          : (tv_closure*)tv_gc_calloc(gc, alloc_size, TV_OBJ_CLOSURE);
    if (!cl) return NULL;
    if (nogc) memset((uint8_t*)cl + sizeof(tv_obj_header), 0, alloc_size - sizeof(tv_obj_header));
    cl->faddr = (uintptr_t*)fn->base;
    cl->envsize = env_size;
    cl->offset = offset;
    cl->ups = (tv_reg*)((uint8_t*)cl + sizeof(tv_closure));
    cl->ptrf = (uint8_t*)cl + sizeof(tv_closure) + env_cap * sizeof(tv_reg);
    cl->upbm = cl->ptrf + ptrf_size;
    cl->func_index = (uint16_t)func_idx;
    return cl;
}

void* tv_asm_closure_alloc(tv_gc* gc, tv_loaded_program* prog,
                            uint32_t* const_base, uint16_t d) {
    uint32_t func_idx = const_base[-(int32_t)d];
    uint32_t packed   = const_base[-(int32_t)(d + 1)];
    uint8_t  env_size = packed & 0xFF;
    uint8_t  offset   = (packed >> 8) & 0xFF;
    return tv_asm_closure_alloc_raw(gc, prog, func_idx, env_size, offset, 0);
}

/* A closure image: a closure whose upvalues are all scalars, kept outside any heap so a
 * channel can carry it to a receiver that builds its own from it (tv_channel.h, TV_CHAN_IMAGE).
 * Nothing in it points into a heap, so it needs no export, no pin and no barrier. It is
 * either copied out of a closure at the send (tv_closure_image_make) or built directly by
 * IMG_ALLOC / IMG_PUSH, which is what the compiler emits for a `when` body: the header's
 * type is TV_OBJ_IMAGE so the send knows it already has an image. The collector ignores a
 * register that points at one (outside the cage and the huge range). */
/* The image a `when` body is built in lives in the process's scratch (one per process, room
 * for 255 upvalues): a body is built and sent before the next one is built, and a mailbox
 * copies it out. Its header's reserved bit says so: freeing it is a no-op, and whoever must
 * keep it (a parked sender's node, a plain channel) takes a malloc'd copy. */
#define TV_IMG_SCRATCH_BIT 1u
#define TV_IMG_SCRATCH_BYTES (sizeof(tv_closure_image) + 255u * sizeof(tv_reg))
int tv_closure_image_is_scratch(const void* image) {
    return (((const tv_obj_header*)image)->_reserved & TV_IMG_SCRATCH_BIT) != 0;
}
#define image_is_scratch tv_closure_image_is_scratch

void* tv_op_image_alloc(tv_core* core, uint32_t d) {
    uint32_t func_idx = core->const_base[-(int32_t)d];
    uint32_t packed   = core->const_base[-(int32_t)(d + 1)];
    if (func_idx >= core->program->num_functions) return NULL;
    uint8_t n = packed & 0xFF;
    tv_process* self = (tv_process*)core->owner_process;
    if (!self->img_scratch) {
        self->img_scratch = TV_MALLOC(TV_IMG_SCRATCH_BYTES);
        if (!self->img_scratch) return NULL;
    }
    tv_closure_image* im = (tv_closure_image*)self->img_scratch;
    memset(im, 0, sizeof(*im));
    im->header.type = TV_OBJ_IMAGE;
    im->header._reserved = TV_IMG_SCRATCH_BIT;
    im->func_index = (uint16_t)func_idx;
    im->envsize = n;
    im->offset = (packed >> 8) & 0xFF;
    return im;
}

int tv_op_image_push(void* image, tv_reg value, int is_null) {
    tv_closure_image* im = (tv_closure_image*)image;
    if (!im || im->fill >= im->envsize) return 0;
    uint8_t i = im->fill++;
    im->ups[i] = value;
    if (is_null) im->upbm[i >> 3] |= (uint8_t)(1u << (i & 7));
    return 1;
}

/* MB_POST: a `when` body whose captures are all scalars, sent without building it first.
 * words[0] is the body's const index (function index, then envsize | offset << 8, as for
 * IMG_ALLOC); words[1..] hold the capture registers, four to a word. Into a mailbox with room
 * the captures go from the registers straight into a slot. Anything else (a plain channel, a
 * full mailbox, a body larger than a slot) builds the scratch image and takes the prefixed
 * send's path, parking included. */
int tv_op_mb_post(tv_core* core, const uint32_t* words, uint8_t chan_reg, uint8_t status_reg, uint8_t ncaps) {
    tv_process* self = (tv_process*)core->owner_process;
    tv_channel* ch = (tv_channel*)core->base[chan_reg].ptr;
    if (!ch) {
        fprintf(stderr, "FATAL: MB_POST: NULL channel handle (typec invariant violated)\n");
        abort();
    }
    uint32_t k = words[0];
    uint32_t func_idx = core->const_base[-(int32_t)k];
    uint32_t packed   = core->const_base[-(int32_t)(k + 1)];
    if (func_idx >= core->program->num_functions || (packed & 0xFF) != ncaps) return -1;
    tv_regfile* rf = core->active_regfile;
    uint32_t abs0 = rf ? (uint32_t)(core->base - rf->regs) : 0;
    if (ch->mb && ncaps <= TV_IMG_INLINE_UPS) {
        tv_check_pending_adoption(core);
        tv_reg ups[TV_IMG_INLINE_UPS];
        uint8_t upbm = 0;
        for (uint8_t i = 0; i < ncaps; i++) {
            uint8_t r = (uint8_t)(words[1 + i / 4] >> (8 * (i % 4)));
            ups[i] = core->base[r];
            if (rf && rf->null_bits && TV_NB_GET(rf, abs0 + r)) upbm |= (uint8_t)(1u << i);
        }
        int st = tv_mb_post_caps(ch, self, (uint16_t)func_idx, ncaps, (uint8_t)(packed >> 8), upbm, ups);
        if (st != TV_CHAN_FULL) return st;
    }
    void* im = tv_op_image_alloc(core, k);
    if (!im) return -1;
    for (uint8_t i = 0; i < ncaps; i++) {
        uint8_t r = (uint8_t)(words[1 + i / 4] >> (8 * (i % 4)));
        tv_op_image_push(im, core->base[r], rf && rf->null_bits && TV_NB_GET(rf, abs0 + r));
    }
    tv_reg v;
    v.ptr = (uintptr_t)im;
    return tv_channel_send_nb(ch, self, v, 0, status_reg, TV_CHAN_IMAGE);
}

/* Drop hooks: `process.closeOnDrop(obj, ch)` makes the channel close when the object is
 * collected — how a shared structure's owner ends once the last handle to it is gone
 * (std.concurrent.shared). The object joins its collector's finalizer list, and the hook
 * lives in the runtime's table, found by the object's address: a heap that is packaged and
 * adopted by another process takes its finalizer entries along, and the hook fires there.
 * The hook holds a reference on the channel until it fires (tvgc_vm_finalize, at mark end of
 * the cycle that finds the object dead, or the heap's destruction). Once the scheduler is
 * shutting down the channel is only released, never closed: nothing may be woken then. */
int tv_op_close_on_drop(tv_core* core, void* obj, tv_channel* ch) {
    tv_runtime* rt = (tv_runtime*)core->runtime;
    if (!rt || !obj || !ch) return 0;
    tv_mutex_lock(&rt->drop_mutex);
    if (rt->ndrop == rt->capdrop) {
        uint32_t cap = rt->capdrop ? rt->capdrop * 2 : 8;
        tv_drop_hook* grown = (tv_drop_hook*)TV_MALLOC(cap * sizeof(tv_drop_hook));
        if (!grown) { tv_mutex_unlock(&rt->drop_mutex); return 0; }
        if (rt->ndrop) memcpy(grown, rt->drop_hooks, rt->ndrop * sizeof(tv_drop_hook));
        TV_FREE(rt->drop_hooks);
        rt->drop_hooks = grown;
        rt->capdrop = cap;
    }
    if (!tvgc_register_finalizer(core->gc, obj)) { tv_mutex_unlock(&rt->drop_mutex); return 0; }
    atomic_fetch_add(&ch->refcount, 1);
    rt->drop_hooks[rt->ndrop].obj = obj;
    rt->drop_hooks[rt->ndrop].ch = ch;
    rt->ndrop++;
    atomic_store_explicit(&rt->drop_count, rt->ndrop, memory_order_release);
    tv_mutex_unlock(&rt->drop_mutex);
    return 1;
}

int tv_drop_hooks_fire(tv_runtime* rt, void* obj) {
    if (!rt || atomic_load_explicit(&rt->drop_count, memory_order_acquire) == 0) return 0;
    tv_channel* found[8];
    int nf = 0;
    tv_mutex_lock(&rt->drop_mutex);
    for (uint32_t i = 0; i < rt->ndrop; ) {
        if (rt->drop_hooks[i].obj != obj) { i++; continue; }
        if (nf < 8) found[nf++] = rt->drop_hooks[i].ch;
        rt->drop_hooks[i] = rt->drop_hooks[--rt->ndrop];
        atomic_store_explicit(&rt->drop_count, rt->ndrop, memory_order_release);
    }
    tv_mutex_unlock(&rt->drop_mutex);
    int quiet = atomic_load_explicit(&rt->scheduler.shutdown, memory_order_acquire) != 0;
    for (int i = 0; i < nf; i++) {
        if (!quiet) tv_channel_close_if_open(found[i], rt);   /* the program may have closed it already */
        tv_channel_release(found[i], rt);
    }
    return nf > 0;
}

void tv_drop_hooks_destroy(tv_runtime* rt) {
    for (uint32_t i = 0; i < rt->ndrop; i++) tv_channel_release(rt->drop_hooks[i].ch, rt);
    rt->ndrop = rt->capdrop = 0;
    atomic_store_explicit(&rt->drop_count, 0, memory_order_relaxed);
    TV_FREE(rt->drop_hooks);
    rt->drop_hooks = NULL;
    tv_mutex_destroy(&rt->drop_mutex);
}

void* tv_closure_image_make(tv_closure* cl) {
    if (!cl) return NULL;
    uint8_t type = tvgc_hdr_load(cl) & TVGC_TYPE_MASK;
    if (type == TV_OBJ_IMAGE) return cl;                            /* built as an image: the send takes it as is; whoever
                                                                     * keeps a scratch image takes a copy (tv_channel.c) */
    if (type != TV_OBJ_CLOSURE) return NULL;
    size_t n = cl->envsize;
    for (size_t i = 0; i < n; i++)
        if (TV_CLOSURE_UPVAL_IS_PTR(cl->ptrf, i)) return NULL;   /* a pointer upvalue: export it instead */
    tv_closure_image* im = (tv_closure_image*)TV_MALLOC(sizeof(*im) + n * sizeof(tv_reg));
    if (!im) return NULL;
    memset(im, 0, sizeof(*im));
    im->header.type = TV_OBJ_IMAGE;
    im->func_index = cl->func_index;
    im->envsize = (uint8_t)n;
    im->offset = cl->offset;
    memcpy(im->upbm, cl->upbm, (n + 7) / 8);
    memcpy(im->ups, cl->ups, n * sizeof(tv_reg));
    return im;
}

void tv_closure_image_free(void* image) {
    if (!image || image_is_scratch(image)) return;
    TV_FREE(image);
}

void* tv_closure_image_from_parts(uint16_t func_index, uint8_t envsize, uint8_t offset,
                                  const uint8_t* upbm, const tv_reg* ups) {
    tv_closure_image* im = (tv_closure_image*)TV_MALLOC(sizeof(*im) + (size_t)envsize * sizeof(tv_reg));
    if (!im) return NULL;
    memset(im, 0, sizeof(*im));
    im->header.type = TV_OBJ_IMAGE;                                /* a heap image: no scratch bit */
    im->func_index = func_index;
    im->envsize = envsize;
    im->offset = offset;
    im->fill = envsize;
    memcpy(im->upbm, upbm, ((size_t)envsize + 7) / 8);
    memcpy(im->ups, ups, (size_t)envsize * sizeof(tv_reg));
    return im;
}

void* tv_closure_image_dup(const void* image) {
    const tv_closure_image* im = (const tv_closure_image*)image;
    size_t bytes = sizeof(*im) + (size_t)im->envsize * sizeof(tv_reg);
    tv_closure_image* copy = (tv_closure_image*)TV_MALLOC(bytes);
    if (!copy) return NULL;
    memcpy(copy, im, bytes);
    copy->header._reserved = 0;                                     /* a heap image, freed like one */
    return copy;
}

/* Replies for `when` expressions. The asker makes a token (its pid and a fresh generation from
 * its pid entry, the counter descriptor waits use too), sends the body with the token as a
 * scalar upvalue, and parks on the generation with the completion port's park. The owner's
 * ASK_REPLY finds the asker parked and writes its register, or finds it still running and
 * marks it early, in which case the asker's own park attempt hands it the value. When the
 * asker's send had to wait for room, the answer can come while it is neither: its generation
 * then goes into ask_done, which ASK_WAIT looks at before and after its park. One ask is
 * outstanding per process at a time, so one slot per process holds the early value. An answer
 * that will never come (the owner ended first, tv_ask_fail) takes the same steps with
 * TV_ASK_FAILED as its null state, and the asker fails at its ASK_WAIT. */
uint64_t tv_op_ask_token(tv_core* core) {
    tv_process* self = (tv_process*)core->owner_process;
    tv_runtime* rt = (tv_runtime*)core->runtime;
    tv_pid_entry* pe = &rt->pid_table.entries[self->pid];
    uint32_t gen = (uint32_t)(atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release) + 1);
    return ((uint64_t)self->pid << 32) | gen;
}

/* The asker's run error when its answer will never come. Called on the asker's own thread, or
 * by the owner's end once it has won the parked asker's wake (tv_ask_fail): either way the
 * asker is not running anything else. */
void tv_set_owner_gone_error(tv_process* p, const char* why) {
    fprintf(stderr, "typev: when: %s (process %u)\n", why, p->pid);
    p->error_code = TV_ERR_OWNER_GONE;
    if (!p->error_msg) {
        char buf[96];
        int n = snprintf(buf, sizeof buf, "when: %s", why);
        if (n > 0 && (p->error_msg = TV_MALLOC((size_t)n + 1)) != NULL) {
            memcpy(p->error_msg, buf, (size_t)n + 1);
            p->error_msg_len = (uint32_t)n;
        }
    }
}

/* SERVE (A = the owned mailbox, B = the owner's value, C = the body register), always followed by
 * a JMP back to it whose A field is the status register: the owner's loop. It takes the next
 * body from the mailbox, as a receive would, and calls it with R[B] as its argument; the body
 * returns to the JMP, which brings it back here (a backward jump: the loop's safepoint) and whose
 * place makes the GC read the owner's frame with SERVE's own map. A sleeping owner is woken with a body
 * already in R[C] and TV_CHAN_OK in the status register (tv_mailbox.c, mb_wake_receiver), or by
 * the close with nothing; `serve_parked` tells SERVE, when it runs again, to look before taking.
 * Returns 0 with *next_pc set: the body's first instruction, or past both words once the
 * mailbox is closed and drained. Else TV_PREEMPT or TV_BLOCKED (resume at this SERVE), or
 * TV_RUN_ERROR. */
int tv_op_serve(tv_core* core, uint32_t* serve_pc, uint32_t** next_pc) {
    uint32_t inst = serve_pc[0];
    uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
    uint8_t st = bc_a(serve_pc[1]);
    tv_process* self = (tv_process*)core->owner_process;
    tv_reg* R = core->base;
    int have = 0;
    if (self->serve_parked) {
        self->serve_parked = 0;
        have = R[st].u64 == TV_CHAN_OK;                   /* woken with a body; else take again */
    }
    if (!have) {
        core->gc_saved_pc = serve_pc;                     /* a take may allocate the body's closure */
        tv_channel* ch = (tv_channel*)R[a].ptr;
        R[c].ptr = 0;                                     /* SERVE's map names it a pointer: no stale value */
        R[st].u64 = TV_CHAN_BLOCKED;                      /* a waker overwrites it */
        self->serve_parked = 1;                           /* before the take: once parked, a waker may run it */
        core->resume_pc = serve_pc;
        int r = tv_mb_take(ch, self, c, st);
        if (r == TV_CHAN_BLOCKED) return TV_BLOCKED;
        self->serve_parked = 0;
        core->resume_pc = NULL;
        if (r == TV_CHAN_CLOSED) { *next_pc = serve_pc + 2; return 0; }
        if (r != TV_CHAN_OK) {
            if (self->error_code == TV_ERR_NONE) self->error_code = TV_ERR_LINK_CASCADE;
            return TV_RUN_ERROR;
        }
    }

    /* the call, as FS_CALL_CL makes it, returning to this SERVE */
    tv_closure* cl = (tv_closure*)R[c].ptr;
    tv_loaded_program* prog = core->program;
    tv_loaded_function* fn = &prog->functions[cl->func_index];
    tv_reg arg = R[b];
    tv_regfile* rf = core->active_regfile;
    uint32_t base = (uint32_t)(core->base - rf->regs);
    uint8_t mr = core->current_max_reg;
    rf->regs[base + mr + 1].u64 = (uint64_t)(uintptr_t)(serve_pc + 1);   /* the body returns to the JMP */
    uint8_t* meta = (uint8_t*)&rf->regs[base + mr + 2].u64;
    rf->regs[base + mr + 2].u64 = 0;
    meta[FRAME_META_DEST] = c;
    meta[FRAME_META_MR]   = mr;
    meta[FRAME_META_TYPE] = FRAME_TYPE_CLOSURE;
    memcpy(&meta[FRAME_META_FUNC_IDX], &core->current_func_idx, sizeof(uint16_t));
    uint32_t nbase = base + FRAME_STRIDE(mr);
    if (__builtin_expect(nbase + fn->framesize > rf->capacity, 0)) {
        int err = tv_regfile_grow(rf, nbase + fn->framesize);
        if (err != TV_OK) { tv_set_grow_error(core, serve_pc + 1, err); return TV_RUN_ERROR; }
    }
    uint64_t* nb = rf->null_bits;
    rf->regs[nbase] = arg;                                 /* the owner's value: never null */
    if (nb) nb[TV_NB_WORD(nbase)] &= ~TV_NB_BIT(nbase);
    for (uint8_t i = 0; i < cl->envsize; i++) {
        uint32_t s = nbase + cl->offset + i;
        rf->regs[s] = cl->ups[i];
        if (nb) {
            if ((cl->upbm[i >> 3] >> (i & 7)) & 1) nb[TV_NB_WORD(s)] |= TV_NB_BIT(s);
            else nb[TV_NB_WORD(s)] &= ~TV_NB_BIT(s);
        }
    }
    core->current_max_reg  = fn->max_reg;
    core->current_func_idx = (uint16_t)cl->func_index;
    core->base             = &rf->regs[nbase];
    core->const_base       = TV_FN_KBASE(prog, fn);
    core->bnt_null_bits_cache = rf->null_bits;
    *next_pc = (uint32_t*)fn->base;
    return 0;
}

/* ASK: a `when` expression's post and wait. The words are MB_POST's, and the last capture
 * register is the body's reply token, which ASK mints first (as ASK_TOKEN would); the ASK_WAIT
 * on that token follows the words and runs inline here when the post does not park. A post that
 * parks resumes at the ASK_WAIT, which then runs on its own. Returns 0 with *next_pc past the
 * ASK_WAIT, TV_BLOCKED, or TV_RUN_ERROR. */
int tv_op_ask(tv_core* core, uint32_t* ask_pc, uint32_t** next_pc) {
    uint32_t inst = ask_pc[0];
    uint8_t a = bc_a(inst), b = bc_b(inst), c = bc_c(inst);
    const uint32_t* words = ask_pc + 1;
    uint32_t* wait_pc = ask_pc + 2 + (c + 3) / 4;
    if (c == 0) return TV_RUN_ERROR;
    uint8_t tok = (uint8_t)(words[1 + (c - 1) / 4] >> (8 * ((c - 1) % 4)));
    core->base[tok].u64 = tv_op_ask_token(core);
    core->resume_pc = wait_pc;                           /* a post that parks: the ASK_WAIT next */
    int st = tv_op_mb_post(core, words, a, b, c);
    if (st == TV_CHAN_BLOCKED) return TV_BLOCKED;
    if (st == TV_CHAN_KILLED) {
        tv_process* self = (tv_process*)core->owner_process;
        if (self->error_code == TV_ERR_NONE) self->error_code = TV_ERR_LINK_CASCADE;
        return TV_RUN_ERROR;
    }
    if (st < 0) return TV_RUN_ERROR;
    core->base[b].u64 = (uint64_t)(uint32_t)st;
    uint32_t w = wait_pc[0];
    core->resume_pc = wait_pc + 1;                       /* a delivered reply resumes past it */
    int rc = tv_op_ask_wait(core, core->base[bc_a(w)].u64, bc_b(w), core->base[bc_c(w)].u64);
    if (rc == 2) return TV_BLOCKED;
    if (rc < 0) return TV_RUN_ERROR;
    core->resume_pc = NULL;
    *next_pc = wait_pc + 1;
    return 0;
}

/* A `when` body that would wait: the owner's run error, raised where it would park. An owner
 * never waits inside a body, so two owners can never wait for each other (the run-time half
 * of the rule). */
void tv_set_body_wait_error(tv_process* p, const char* what) {
    fprintf(stderr, "typev: when: a body may not wait (%s, process %u)\n", what, p->pid);
    p->error_code = TV_ERR_WHEN_WAIT;
    if (!p->error_msg) {
        static const char msg[] = "when: a body may not wait";
        if ((p->error_msg = TV_MALLOC(sizeof msg)) != NULL) {
            memcpy(p->error_msg, msg, sizeof msg);
            p->error_msg_len = (uint32_t)(sizeof msg - 1);
        }
    }
}

void tv_set_not_owner_error(tv_process* p, const char* what) {
    fprintf(stderr, "typev: an inbox has one receiver, and it is another process (%s, process %u)\n", what, p->pid);
    p->error_code = TV_ERR_NOT_OWNER;
    if (!p->error_msg) {
        static const char msg[] = "an inbox has one receiver";
        if ((p->error_msg = TV_MALLOC(sizeof msg)) != NULL) {
            memcpy(p->error_msg, msg, sizeof msg);
            p->error_msg_len = (uint32_t)(sizeof msg - 1);
        }
    }
}

void tv_set_capture_copy_error(tv_process* p) {
    fprintf(stderr, "typev: channel: a message builder captured a value that is not lightweight (process %u)\n", p->pid);
    p->error_code = TV_ERR_GENERIC;
    if (!p->error_msg) {
        static const char msg[] = "channel: a message builder captured a value that is not lightweight";
        if ((p->error_msg = TV_MALLOC(sizeof msg)) != NULL) {
            memcpy(p->error_msg, msg, sizeof msg);
            p->error_msg_len = (uint32_t)(sizeof msg - 1);
        }
    }
}

void tv_set_message_copy_error(tv_process* p) {
    fprintf(stderr, "typev: channel: a string over 4 GiB cannot be copied into a message (process %u)\n", p->pid);
    p->error_code = TV_ERR_GENERIC;
    if (!p->error_msg) {
        static const char msg[] = "channel: a string over 4 GiB cannot be copied into a message";
        if ((p->error_msg = TV_MALLOC(sizeof msg)) != NULL) {
            memcpy(p->error_msg, msg, sizeof msg);
            p->error_msg_len = (uint32_t)(sizeof msg - 1);
        }
    }
}

void tv_op_ask_reply(tv_core* core, uint64_t token, tv_reg value, uint32_t nb, uint32_t mode) {
    tv_runtime* rt = (tv_runtime*)core->runtime;
    tv_pid_table* pt = &rt->pid_table;
    tv_process* self = (tv_process*)core->owner_process;
    if (self) self->serve_tok = 0;                 /* answered: this owner's end no longer fails it */
    /* The answer as a channel slot carries a message: a scalar with its null state; an object
     * exported from this heap, the slot holding a pid reference on this process; a channel with
     * a reference of its own. Whatever is not delivered is dropped the way a slot is. */
    tv_channel_slot slot = { .value = value, .sender_pid = nb, .export_handle = 0 };
    if (mode == 2 && value.ptr && self) {
        slot.export_handle = tv_export_alloc(&self->export_table, (void*)value.ptr);   /* never fails: it ends the program */
        slot.export_control = tv_export_capture_owner_lease(&self->export_table,
            slot.export_handle, &slot.export_generation);
        slot.sender_pid = self->pid;
        tv_pid_ref_inc(pt, self->pid);
    } else if (mode == 3 && value.ptr) {
        atomic_fetch_add(&((tv_channel*)value.ptr)->refcount, 1);
        slot.export_handle = TV_EXPORT_HANDLE_CHAN;
        slot.sender_pid = 0;
    }
    int held = slot.export_handle != 0;
    uint32_t pid = (uint32_t)(token >> 32), gen = (uint32_t)token;
    if (pid >= pt->capacity) {
        if (held) tv_chan_slots_drop(rt, &slot, 1);
        return;
    }
    tv_pid_ref_inc(pt, pid);                       /* the asker's struct stays while we touch it */
    tv_process* t = tv_pid_lookup_exact_live(pt, pid);
    /* the token must be the entry's newest generation: a recycled slot, or an asker that has
     * moved on, has issued a newer one, and a stale answer must not mark it early */
    if (t && (uint32_t)atomic_load_explicit(&pt->entries[pid].io_gen, memory_order_acquire) == gen) {
        t->ask_slot = slot;
        if (held) {
            /* the asker's end drops a held slot it finds; an asker already ended finds nothing,
             * and the answer drops itself */
            uint8_t empty = 0;
            if (!atomic_compare_exchange_strong_explicit(&t->ask_held, &empty, 1,
                                                         memory_order_acq_rel, memory_order_acquire)) {
                tv_chan_slots_drop(rt, &slot, 1);
                tv_pid_ref_dec(rt, pid);
                return;
            }
        }
        atomic_thread_fence(memory_order_release);
        tv_ps_deliver d = tv_ps_deliver_or_mark_early(&t->packed_state, (uintptr_t)gen);
        if (d == TV_PS_NOT_DELIVERED) {
            /* Neither parked on this answer nor running: the asker's send waited for room and
             * the owner's refill woke it, so it is ready to run, or still parked as that sender.
             * The answer stays in ask_done, then the state is looked at once more; the asker
             * looks at ask_done after its park, and one of the two sees the other. */
            atomic_store_explicit(&t->ask_done, gen, memory_order_seq_cst);
            atomic_thread_fence(memory_order_seq_cst);
            if (tv_ps_wake_on(&t->packed_state, TV_PROC_WAITING_FD, (uintptr_t)gen))
                d = TV_PS_DELIVERED;
        }
        if (d == TV_PS_DELIVERED) {                /* parked: it resumes past ASK_WAIT with R[dst] set */
            if (held) atomic_store_explicit(&t->ask_held, 0, memory_order_relaxed);   /* ours: it is parked */
            tv_chan_deliver_slot(t, t->ask_dst, &t->ask_slot);
            /* Where the asker runs. An owner that asked another owner goes back to its own
             * worker. An owner with more queued keeps its thread, and the asker goes back to the
             * worker it last ran on, or onto this worker's deque if that is here. An owner with
             * nothing queued is about to park: the asker runs next on its worker, where no other
             * worker can take it. On a deque every answer would be stolen by an idle worker, and
             * every round trip would cross threads twice. */
            tv_worker* w = (tv_worker*)core->current_worker;
            if (w) {
                bool notify;
                if (t->serve)
                    notify = tv_scheduler_handoff_local(w, t);
                else if (self && self->serve
                         && tv_mb_pending(atomic_load_explicit(&self->owned_mb, memory_order_relaxed)))
                    notify = tv_scheduler_send_home(w, t);
                else
                    notify = tv_scheduler_run_next(w, t);
                if (notify) tv_scheduler_notify_work(w->scheduler);
            } else {
                tv_scheduler_submit(t->core.scheduler, t);
            }
        }
    } else if (held) {
        tv_chan_slots_drop(rt, &slot, 1);          /* stale: nobody will take it */
    }
    tv_pid_ref_dec(rt, pid);
}

/* An owner's end, for a body it can no longer answer (tv_mailbox.c, tv_mb_owner_end). Only an
 * unanswered token comes here, so the asker is still waiting on it, or about to: TV_ASK_FAILED
 * goes in by the reply's own steps, and a running or ready asker fails at its ASK_WAIT. An
 * asker parked on the answer is this caller's once woken: its error is set, it is marked
 * killed, and it ends as soon as it is dispatched, without running past its ASK_WAIT. */
void tv_ask_fail(tv_runtime* rt, uint64_t token) {
    tv_pid_table* pt = &rt->pid_table;
    uint32_t pid = (uint32_t)(token >> 32), gen = (uint32_t)token;
    if (pid >= pt->capacity) return;
    tv_pid_ref_inc(pt, pid);
    tv_process* t = tv_pid_lookup_exact_live(pt, pid);
    if (t && (uint32_t)atomic_load_explicit(&pt->entries[pid].io_gen, memory_order_acquire) == gen) {
        t->ask_slot.value.u64 = 0;
        t->ask_slot.export_handle = 0;
        t->ask_slot.sender_pid = TV_ASK_FAILED;
        atomic_thread_fence(memory_order_release);
        tv_ps_deliver d = tv_ps_deliver_or_mark_early(&t->packed_state, (uintptr_t)gen);
        if (d == TV_PS_NOT_DELIVERED) {
            atomic_store_explicit(&t->ask_done, gen, memory_order_seq_cst);
            atomic_thread_fence(memory_order_seq_cst);
            if (tv_ps_wake_on(&t->packed_state, TV_PROC_WAITING_FD, (uintptr_t)gen))
                d = TV_PS_DELIVERED;
        }
        if (d == TV_PS_DELIVERED) {
            tv_set_owner_gone_error(t, "the owner ended before answering");
            tv_ps_or_kill_flags(&t->packed_state, TV_KILL_FATAL);
            tv_scheduler_submit(t->core.scheduler, t);
        }
    }
    tv_pid_ref_dec(rt, pid);
}

/* The answer into the asker's register, with what it carries (an import of the owner's
 * export, a channel reference); one that will never come is the asker's run error. */
static int ask_take(tv_core* core, tv_process* self, uint8_t dst) {
    tv_channel_slot* sl = &self->ask_slot;
    if (!sl->export_handle && sl->sender_pid == TV_ASK_FAILED) {
        tv_set_owner_gone_error(self, "the owner ended before answering");
        return -1;
    }
    if (sl->export_handle) atomic_store_explicit(&self->ask_held, 0, memory_order_relaxed);
    tv_chan_deliver_slot(self, dst, sl);
    return 0;
}

int tv_op_ask_wait(tv_core* core, uint64_t token, uint8_t dst, uint64_t status) {
    tv_process* self = (tv_process*)core->owner_process;
    uint32_t gen = (uint32_t)token;
    /* the mailbox refused the body (closed, or its owner has ended): nothing will answer it */
    if (status != TV_CHAN_OK) {
        tv_set_owner_gone_error(self, "the shared structure is closed");
        return -1;
    }
    if (self->in_body) {                           /* an owner asking from inside a body */
        tv_set_body_wait_error(self, "a when expression");
        return -1;
    }
    self->ask_dst = dst;
    /* A worker with nothing else to run waits a bounded while for the answer before the park:
     * the owner runs elsewhere, so the answer is a few hundred nanoseconds away, and an answer
     * that finds the asker running wakes nobody. A worker with other work (the owner itself,
     * queued here by the send) parks at once, and so does one that gets work, or a kill,
     * while it waits. */
    tv_worker* w = (tv_worker*)core->current_worker;
    if (w && tv_scheduler_worker_may_sleep(w)) {
        for (int i = 0; i < TV_CHAN_SPIN; i++) {
            tv_packed_state_t ps = tv_ps_load(&self->packed_state);
            if (ps_early(ps)) break;
            if (atomic_load_explicit(&self->ask_done, memory_order_acquire) == gen) break;
            if ((i & 63) == 63 && ((ps_kill_flags(ps) & TV_KILL_FATAL) || !tv_scheduler_worker_may_sleep(w)))
                break;
            tv_cpu_pause();
        }
    }
    /* the answer came while this process was not running (tv_op_ask_reply) */
    if (atomic_load_explicit(&self->ask_done, memory_order_seq_cst) == gen)
        return ask_take(core, self, dst);
    for (;;) {
        switch (tv_ps_park_fd_unless_early(&self->packed_state, (uintptr_t)gen)) {
        case TV_PS_PARKED:
            /* the reply left the answer in ask_done after the look above: wake up again,
             * unless the reply's own second look delivered first (or a killer woke us) */
            atomic_thread_fence(memory_order_seq_cst);
            if (atomic_load_explicit(&self->ask_done, memory_order_seq_cst) == gen
                && tv_ps_wake_on(&self->packed_state, TV_PROC_WAITING_FD, (uintptr_t)gen)) {
                tv_ps_dispatch(&self->packed_state);
                return ask_take(core, self, dst);
            }
            return 2;
        case TV_PS_TOOK_EARLY:                     /* the reply came first: it is in the slot */
            tv_ps_dispatch(&self->packed_state);   /* READY back to RUNNING: it never left this worker */
            atomic_thread_fence(memory_order_acquire);
            return ask_take(core, self, dst);
        case TV_PS_KILLED:
            if (self->error_code == TV_ERR_NONE) self->error_code = TV_ERR_LINK_CASCADE;
            return -1;
        }
    }
}

/* A serving process (SHARED_SPAWN) runs each delivered body once and never keeps it, so the
 * closure of the previous body is refilled instead of allocating one per message. The
 * process roots it (tvgc_vm.c), and the collector does not move objects. */
#define TV_RESIDENT_ENV 16u

tv_closure* tv_closure_for_image(tv_core* core, uint8_t reg, uint16_t func_index,
                                 uint8_t envsize, uint8_t offset, int resident) {
    tv_process* self = (tv_process*)core->owner_process;
    tv_closure* cl;
    /* built in the RECEIVER's heap, possibly on the sender's thread while the receiver is
     * parked, so no collection may start here. Only a body taken from the mailbox refills
     * the resident closure: a closure received on a plain channel may be kept by the body. */
    if (resident && self && self->serve) {
        cl = self->resident_cl;
        if (!(cl && envsize <= self->resident_cap)) {
            uint8_t cap = envsize > TV_RESIDENT_ENV ? envsize : (uint8_t)TV_RESIDENT_ENV;
            cl = (tv_closure*)tv_asm_closure_alloc_raw(core->gc, core->program, func_index, cap, offset, 1);
            self->resident_cl = cl;
            self->resident_cap = cl ? cap : 0;
        }
        if (cl) {
            cl->faddr = (uintptr_t*)core->program->functions[func_index].base;
            cl->func_index = func_index;
            cl->offset = offset;
            cl->envsize = envsize;
        }
    } else {
        cl = (tv_closure*)tv_asm_closure_alloc_raw(core->gc, core->program, func_index, envsize, offset, 1);
    }
    if (cl) cl->envcounter = envsize;
    core->base[reg].ptr = (uintptr_t)cl;
    return cl;
}

int tv_closure_image_materialize(tv_core* core, uint8_t reg, void* image, int free_it) {
    tv_closure_image* im = (tv_closure_image*)image;
    tv_closure* cl = NULL;
    if (im) {
        size_t n = im->envsize;
        cl = tv_closure_for_image(core, reg, im->func_index, (uint8_t)n, im->offset, 0);
        if (cl) {
            memcpy(cl->ups, im->ups, n * sizeof(tv_reg));
            memcpy(cl->upbm, im->upbm, (n + 7) / 8);
        }
        if (free_it) tv_closure_image_free(im);
    }
    core->base[reg].ptr = (uintptr_t)cl;
    return cl != NULL;
}

void* tv_asm_coro_alloc(tv_gc* gc, tv_loaded_program* prog,
                         uint32_t* const_base, uint16_t d) {
    uint32_t func_idx = const_base[-(int32_t)d];
    if (func_idx >= prog->num_functions) return NULL;
    tv_loaded_function* fn = &prog->functions[func_idx];
    tv_coroutine* coro = (tv_coroutine*)tv_gc_calloc(gc, sizeof(tv_coroutine), TV_OBJ_COROUTINE);
    if (!coro) return NULL;
    coro->entry_base = fn->base;
    coro->entry_max_reg = fn->max_reg;
    tv_regfile_init(&coro->regfile, 256, prog->has_bnt);
    coro->current_max_reg = fn->max_reg;
    coro->current_func_idx = (uint16_t)func_idx;
    coro->saved_kbase = TV_FN_KBASE(prog, fn);
    coro->ip = (uint64_t)(uintptr_t)fn->base;
    coro->state = TV_COROUTINE_CREATED;
    if (TV_UNLIKELY(!tvgc_register_finalizer(gc, coro))) {
        tv_regfile_free(&coro->regfile);
        return NULL;
    }
    return coro;
}

void* tv_asm_coro_alloc_from(tv_gc* gc, tv_loaded_program* prog, tv_closure* cl) {
    if (__builtin_expect(cl->func_index >= prog->num_functions, 0)) return NULL;
    tv_coroutine* coro = (tv_coroutine*)tv_gc_calloc(gc, sizeof(tv_coroutine), TV_OBJ_COROUTINE);
    if (!coro) return NULL;
    coro->entry_base = (uint32_t*)cl->faddr;
    uint8_t max_reg = prog->functions[cl->func_index].max_reg;
    coro->entry_max_reg = max_reg;
    tv_regfile_init(&coro->regfile, 256, prog->has_bnt);
    coro->current_max_reg = max_reg;
    coro->current_func_idx = cl->func_index;
    coro->saved_kbase = TV_FN_KBASE(prog, &prog->functions[cl->func_index]);
    coro->closure = cl;
    coro->ip = (uint64_t)(uintptr_t)cl->faddr;
    coro->state = TV_COROUTINE_CREATED;
    if (TV_UNLIKELY(!tvgc_register_finalizer(gc, coro))) {
        tv_regfile_free(&coro->regfile);
        return NULL;
    }
    return coro;
}

void* tv_asm_chan_new(tv_core* core, uint64_t capacity, int mailbox) {
    tv_channel* ch = tv_channel_create(mailbox ? 0 : capacity);
    if (mailbox) {
        ch->mb = tv_mailbox_create(capacity);
        if (!ch->mb) { fprintf(stderr, "FATAL: mailbox: ring alloc failed\n"); abort(); }
    }
    tv_proc_chan_add((tv_process*)core->owner_process, ch);
    TV_STAT_INC((tv_runtime*)core->runtime, channels_created);
    return ch;
}

void tv_asm_chan_close(tv_core* core, uint8_t a) {
    tv_reg* R = core->base;
    tv_channel* ch = (tv_channel*)R[a].ptr;
    tv_runtime* rt = (tv_runtime*)core->runtime;

    tv_check_pending_adoption(core);
    tv_channel_close(ch, rt);
}

int tv_asm_chan_try_recv(tv_core* core, uint8_t a, uint8_t b, uint8_t c) {
    tv_reg* R = core->base;
    tv_channel* ch = (tv_channel*)R[b].ptr;
    tv_process* this_proc = (tv_process*)core->owner_process;

    if (!ch) {
        fprintf(stderr, "FATAL: %s: NULL channel handle (typec invariant violated)\n", __func__);
        abort();
    }

    if (ch->mb) {                                        /* a mailbox's messages are in its ring */
        int mst = tv_mb_try_take(ch, this_proc, a);
        if (mst == TV_CHAN_KILLED) return -1;
        R[c].u64 = (uint64_t)mst;
        return 0;
    }

    chan_lock(ch);

    size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
    size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);

    if (ch->closed && t == h) {
        chan_unlock(ch);
        R[c].u64 = (uint64_t)TV_CHAN_CLOSED;


        return 0;
    }

    if (t > h) {
        tv_channel_slot* slot = &ch->buffer[h & ch->mask];
        R[a] = slot->value;
        tv_chan_nb_deliver(core, a, slot->export_handle, slot->sender_pid);

        if (slot->export_handle == TV_EXPORT_HANDLE_CHAN) {
            tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)slot->value.ptr);
        } else if (slot->export_handle) {
            tv_foreign_ref_add_lease(this_proc, (void*)slot->value.ptr,
                slot->sender_pid, slot->export_handle,
                slot->export_generation, slot->export_control);
            tv_pid_ref_dec((tv_runtime*)core->runtime,
                            slot->sender_pid);
        } else {

        }

        atomic_store_explicit(&ch->head, h + 1, memory_order_relaxed);

        tv_process* woken = NULL;
        while (ch->senders.head) {
            tv_wait_node* snode = wq_pop(&ch->senders);
            if (!snode) break;

            tv_channel_slot* fill = &ch->buffer[t & ch->mask];
            if (snode->select_token) {
                tv_reg saved_value = snode->value;
                uint32_t saved_export_handle = snode->export_handle;
                uint32_t saved_sender_pid = snode->sender_pid;
                uint32_t saved_export_generation = snode->export_generation;
                tv_export_control* saved_export_control = snode->export_control;
                tv_process* sel_woken = NULL;
                if (chan_try_claim_select(snode, ch, &sel_woken)) {
                    continue;
                }
                fill->value = saved_value;
                fill->export_handle = saved_export_handle;
                fill->sender_pid = saved_sender_pid;
                fill->export_generation = saved_export_generation;
                fill->export_control = saved_export_control;
                atomic_store_explicit(&ch->tail, t + 1, memory_order_relaxed);
                chan_unlock(ch);
                if (sel_woken) woken = sel_woken;
                goto try_recv_wake;
            }

            fill->value = snode->value;
            fill->export_handle = snode->export_handle;
            fill->sender_pid = snode->sender_pid;
            fill->export_generation = snode->export_generation;
            fill->export_control = snode->export_control;
            atomic_store_explicit(&ch->tail, t + 1, memory_order_relaxed);
            {
                bool sn_ok = tv_ps_wake(&snode->process->packed_state, TV_PROC_WAITING_CHAN);
                if (sn_ok) {
                    snode->process->core.base[snode->status_reg].u64 = TV_CHAN_OK;
                    woken = snode->process;
                }
            }
            tv_wait_node_consume(snode);
            chan_unlock(ch);
            goto try_recv_wake;
        }

        chan_unlock(ch);
        R[c].u64 = (uint64_t)TV_CHAN_OK;

        return 0;

    try_recv_wake:
        if (woken) {
            tv_worker* w = (tv_worker*)core->current_worker;
            if (w) {
                if (tv_scheduler_handoff_local(w, woken))
                    tv_scheduler_notify_work(w->scheduler);
            } else {
                tv_scheduler_submit(woken->core.scheduler, woken);
            }
        }
        R[c].u64 = (uint64_t)TV_CHAN_OK;

        return 0;
    }

    {
        tv_process* woken = NULL;
        while (ch->senders.head) {
            tv_wait_node* snode = wq_pop(&ch->senders);
            if (!snode) break;

            if (snode->select_token) {
                tv_reg saved_value = snode->value;
                uint32_t saved_export_handle = snode->export_handle;
                uint32_t saved_sender_pid = snode->sender_pid;
                tv_process* sel_woken = NULL;
                uint32_t saved_export_generation = snode->export_generation;
                tv_export_control* saved_export_control = snode->export_control;
                if (chan_try_claim_select(snode, ch, &sel_woken)) {
                    continue;
                }
                R[a] = saved_value;
                tv_chan_nb_deliver(core, a, saved_export_handle, saved_sender_pid);
                if (saved_export_handle == TV_EXPORT_HANDLE_CHAN) {
                    tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)saved_value.ptr);
                } else if (saved_export_handle) {
                    tv_foreign_ref_add_lease(this_proc, (void*)saved_value.ptr,
                        saved_sender_pid, saved_export_handle,
                        saved_export_generation, saved_export_control);
                    tv_pid_ref_dec((tv_runtime*)core->runtime,
                                   saved_sender_pid);
                } else {

                }
                woken = sel_woken;
                chan_unlock(ch);

                if (woken) {
                    tv_worker* w = (tv_worker*)core->current_worker;
                    if (w) {
                        if (tv_scheduler_handoff_local(w, woken))
                            tv_scheduler_notify_work(w->scheduler);
                    } else {
                        tv_scheduler_submit(woken->core.scheduler, woken);
                    }
                }

                R[c].u64 = (uint64_t)TV_CHAN_OK;
                return 0;
            }

            R[a] = snode->value;
            tv_chan_nb_deliver(core, a, snode->export_handle, snode->sender_pid);
            if (snode->export_handle == TV_EXPORT_HANDLE_CHAN) {
                tv_proc_chan_add(this_proc, (tv_channel*)(uintptr_t)snode->value.ptr);
            } else if (snode->export_handle) {
                tv_foreign_ref_add_lease(this_proc, (void*)snode->value.ptr,
                    snode->sender_pid, snode->export_handle,
                    snode->export_generation, snode->export_control);
                tv_pid_ref_dec((tv_runtime*)core->runtime,
                                snode->sender_pid);
            } else {

            }

            {
                bool sn_ok = tv_ps_wake(&snode->process->packed_state, TV_PROC_WAITING_CHAN);
                if (sn_ok) {
                    snode->process->core.base[snode->status_reg].u64 = TV_CHAN_OK;
                    woken = snode->process;
                }
            }
            tv_wait_node_consume(snode);
            chan_unlock(ch);

            if (woken) {
                tv_worker* w = (tv_worker*)core->current_worker;
                if (w) {
                    if (tv_scheduler_handoff_local(w, woken))
                        tv_scheduler_notify_work(w->scheduler);
                } else {
                    tv_scheduler_submit(woken->core.scheduler, woken);
                }
            }

            R[c].u64 = (uint64_t)TV_CHAN_OK;

            return 0;
        }
    }

    chan_unlock(ch);
    R[c].u64 = (uint64_t)TV_CHAN_EMPTY;
    return 0;
}

void tv_asm_chan_try_send(tv_core* core, uint8_t a, uint8_t b, uint8_t c) {
    tv_reg* R = core->base;
    tv_channel* ch = (tv_channel*)R[a].ptr;
    tv_process* this_proc = (tv_process*)core->owner_process;

    if (!ch) {
        fprintf(stderr, "FATAL: %s: NULL channel handle (typec invariant violated)\n", __func__);
        abort();
    }

    chan_lock(ch);

    if (ch->closed) {
        chan_unlock(ch);
        R[c].u64 = (uint64_t)TV_CHAN_CLOSED;

        return;
    }

    tv_process* woken = NULL;
    int result = tv_channel_send_locked(ch, this_proc, R[b], 0, &woken);
    if (result == TV_CHAN_OK) {
        chan_unlock(ch);
        R[c].u64 = (uint64_t)TV_CHAN_OK;

        if (woken) {
            tv_worker* w = (tv_worker*)core->current_worker;
            if (w) {
                if (tv_scheduler_handoff_local(w, woken))
                    tv_scheduler_notify_work(w->scheduler);
            } else {
                tv_scheduler_submit(woken->core.scheduler, woken);
            }
        }
        return;
    }

    chan_unlock(ch);
    R[c].u64 = (uint64_t)TV_CHAN_FULL;

}


int tv_asm_fs_ret(tv_core* core) {
    tv_regfile* rf = core->active_regfile;
    uint32_t base = (uint32_t)(core->base - rf->regs);

    uint32_t ret_inst = core->resume_pc[-1];
    uint8_t  rbase    = bc_a(ret_inst);
    uint16_t raw_d    = bc_d(ret_inst);
    uint16_t nresults = raw_d & 0x7FFF;
    uint8_t  ret_is_ptr = raw_d >> 15;

    if (__builtin_expect(base == 0, 0)) {
        tv_process* p = (tv_process*)core->owner_process;
        if (p && nresults > 0) {
            tv_reg* R = core->base;
            p->result.u64 = R[rbase].u64;
            p->result_is_ptr = ret_is_ptr;
            if (ret_is_ptr)
                p->features |= TV_FEAT_RESULT_IS_PTR;
        }
        return 1;
    }

    uint32_t callee_base = base;

    uint64_t saved_pc_val = rf->regs[base - 2].u64;
    uint8_t*  meta        = (uint8_t*)&rf->regs[base - 1].u64;

    uint8_t  dest_reg    = meta[FRAME_META_DEST];
    uint8_t  caller_mr   = meta[FRAME_META_MR];
    uint16_t caller_func = *(uint16_t*)&meta[FRAME_META_FUNC_IDX];
    uint32_t caller_base = base - FRAME_STRIDE(caller_mr);

    core->current_max_reg  = caller_mr;
    core->current_func_idx = caller_func;
    core->base             = &rf->regs[caller_base];
    core->resume_pc        = (uint32_t*)(uintptr_t)saved_pc_val;
    core->const_base       = TV_FN_KBASE(core->program, &core->program->functions[caller_func]);

    tv_reg* R = core->base;
    for (uint16_t i = 0; i < nresults; i++) {
        R[dest_reg + i] = rf->regs[callee_base + rbase + i];
    }

    return 0;
}



void* tv_op_struct_alloc(tv_core* core, uint32_t shape_id) {
    return tv_asm_struct_alloc(core->gc, core->program, shape_id);
}

void* tv_op_class_alloc(tv_core* core, uint32_t shape_id) {
    return tv_asm_class_alloc(core->gc, core->program, shape_id);
}

void* tv_op_array_alloc(tv_core* core, uint64_t len, uint8_t shape_byte) {
    return tv_asm_arr_alloc(core->gc, len, shape_byte);
}

void* tv_op_array_slice(tv_core* core, tv_array* src,
                        uint64_t start, uint64_t end) {
    return tv_asm_arr_slice(core, src, start, end);
}

int tv_op_array_extend_from(tv_core* core, tv_array* dest,
                            tv_array* src, uint64_t start) {
    return tv_asm_arr_extend_from(core, dest, src, start);
}

void* tv_op_str_alloc(tv_core* core, uint32_t str_idx) {
    tv_loaded_program* prog = core->program;
    if (str_idx >= prog->num_strings) return NULL;
    return prog->literals[str_idx];
}

void* tv_op_closure_alloc(tv_core* core, uint16_t d) {
    return tv_asm_closure_alloc(core->gc, core->program, core->const_base, d);
}

void* tv_op_coro_alloc(tv_core* core, uint16_t d) {
    return tv_asm_coro_alloc(core->gc, core->program, core->const_base, d);
}

void* tv_op_coro_alloc_from(tv_core* core, tv_closure* cl) {
    if (TV_UNLIKELY(!cl)) { tv_set_null_deref_error(core, NULL); return NULL; }
    return tv_asm_coro_alloc_from(core->gc, core->program, cl);
}

void* tv_op_chan_new(tv_core* core, uint64_t capacity, int mailbox) {
    return tv_asm_chan_new(core, capacity, mailbox);
}


int tv_op_chan_send(tv_core* core, tv_channel* ch,
                    tv_reg val, uint8_t status_reg) {
    tv_process* this_proc = (tv_process*)core->owner_process;
    int status = tv_channel_send(ch, this_proc, val, 0, status_reg);
    if (status == TV_CHAN_BLOCKED) return 2;
    if (status == TV_CHAN_KILLED) {
        if (this_proc->error_code == TV_ERR_NONE) this_proc->error_code = TV_ERR_LINK_CASCADE;
        return -1;
    }
    core->base[status_reg].u64 = (uint64_t)(uint32_t)status;
    core->resume_pc = NULL;
    return 0;
}

int tv_op_chan_recv(tv_core* core, tv_channel* ch,
                    uint8_t dest_reg, uint8_t status_reg) {
    tv_process* this_proc = (tv_process*)core->owner_process;
    int status = tv_channel_recv(ch, this_proc, dest_reg, status_reg);
    if (status == TV_CHAN_BLOCKED) return 2;
    if (status == TV_CHAN_KILLED) {
        if (this_proc->error_code == TV_ERR_NONE) this_proc->error_code = TV_ERR_LINK_CASCADE;
        return -1;
    }
    core->base[status_reg].u64 = (uint64_t)(uint32_t)status;
    core->resume_pc = NULL;
    return 0;
}

void tv_op_chan_close(tv_core* core, tv_channel* ch) {
    tv_runtime* rt = (tv_runtime*)core->runtime;
    tv_check_pending_adoption(core);
    tv_channel_close(ch, rt);
}



extern tv_proc_wrapper* proc_wrapper_alloc_init(tv_core* core, tv_process* child);

void* tv_op_proc_spawn(tv_core* core, uint32_t func_idx) {
    tv_loaded_program* prog = core->program;
    if (func_idx >= prog->num_functions) return NULL;
    tv_process* this_proc = (tv_process*)core->owner_process;
    tv_runtime* rt = (tv_runtime*)core->runtime;
    tv_process* child = tv_process_create(rt, this_proc, func_idx);
    if (child) child->has_chan_arg = 0;
    return child;
}

void* tv_op_proc_spawn_cl(tv_core* core, tv_closure* cl) {
    tv_process* this_proc = (tv_process*)core->owner_process;
    tv_runtime* rt = (tv_runtime*)core->runtime;
    tv_process* child = tv_process_create_from_base(rt, this_proc, cl->func_index);
    if (!child) return NULL;
    child->has_chan_arg = 0;
    uint8_t offset = cl->offset;
    for (uint8_t i = 0; i < cl->envsize; i++) {
        uint8_t dst_reg = i + offset;
        child->core.base[dst_reg] = cl->ups[i];
        tv_regfile* child_rf = child->core.active_regfile;
        if (child_rf && child_rf->null_bits) {
            if ((cl->upbm[i >> 3] >> (i & 7)) & 1) TV_NB_SET(child_rf, dst_reg);
            else TV_NB_CLR(child_rf, dst_reg);
        }
        if (TV_CLOSURE_UPVAL_IS_PTR(cl->ptrf, i)) {
            void* ptr = (void*)cl->ups[i].ptr;
            uint32_t eh = tv_export_alloc(&this_proc->export_table, ptr);
            tv_foreign_ref_add(child, ptr, this_proc->pid, eh);
        }
    }
    return child;
}

void tv_op_proc_set_arg(tv_process* child, uint8_t slot, tv_reg val) {
    child->core.base[slot] = val;
}

void tv_op_proc_set_arg_chan(tv_core* core, tv_process* child,
                             uint8_t slot, tv_channel* ch) {
    (void)core;
    atomic_fetch_add(&ch->refcount, 1);
    tv_proc_chan_add(child, ch);
    child->has_chan_arg = 1;
    child->core.base[slot].ptr = (uintptr_t)ch;
}

void tv_op_proc_set_arg_ptr(tv_core* core, tv_process* child,
                            uint8_t slot, void* ptr) {
    child->core.base[slot].ptr = (uintptr_t)ptr;
    if (ptr) {
        tv_process* this_proc = (tv_process*)core->owner_process;
        tv_runtime* rt = (tv_runtime*)core->runtime;
        (void)rt;
        uint32_t eh = tv_export_alloc(&this_proc->export_table, ptr);
        tv_foreign_ref_add(child, ptr, this_proc->pid, eh);
#if defined(__SANITIZE_ADDRESS__) || TV_HAS_FEATURE(address_sanitizer)
        {
            extern int tv_export_log_on(void);
            if (tv_export_log_on())
                fprintf(stderr, "[exlog setarg] child=%u ptr=%p h=%u owner=%u t=%p\n",
                        child->pid, ptr, eh, this_proc->pid,
                        (void*)&this_proc->export_table);
        }
#endif
    }
}

/* SHARED_SPAWN: the owner of a shared structure. The process runs the VM's own entry
 * (tvloader.c, tv_program_add_owner_entries) with the mailbox's receiver and the thunk as its
 * arguments; it owns the mailbox before it starts, so however it ends, even killed before its
 * first instruction, the mailbox closes and the askers it leaves fail (tv_mailbox.c,
 * tv_mb_owner_end). The thunk is exported to it before anything is allocated here. Returns the
 * process handle, or NULL. */
void* tv_op_shared_spawn(tv_core* core, tv_channel* rx, void* thunk, int ptr) {
    tv_loaded_program* prog = core->program;
    if (!rx || !rx->mb || !prog->owner_entry) return NULL;
    tv_process* child = (tv_process*)tv_op_proc_spawn(core, (uint32_t)prog->owner_entry + (ptr ? 0u : 1u));
    if (!child) {
        tv_channel_close_if_open(rx, (tv_runtime*)core->runtime);
        return tv_proc_table_full(core);
    }
    tv_op_proc_set_arg_chan(core, child, 0, rx);
    tv_op_proc_set_arg_ptr(core, child, 1, thunk);
    child->serve = 1;                                    /* not running yet: nobody else sees these */
    atomic_store_explicit(&child->owned_mb, rx, memory_order_release);
    return tv_op_proc_start(core, child, 0);
}

void* tv_op_proc_start(tv_core* core, tv_process* child,
                       uint8_t fire_and_forget) {
    if (TV_UNLIKELY(!child))
        return fire_and_forget ? NULL : tv_proc_table_full(core);
    tv_runtime* rt_start = (tv_runtime*)core->runtime;
    tv_worker* w = (tv_worker*)core->current_worker;
    /* Transfer a counted slot before publishing the child. Even a child
     * that blocks and finishes elsewhere already owns its count. */
    if (w && w->live_credit) {
        w->live_credit = 0;
    } else if (rt_start) {
        atomic_fetch_add_explicit(&rt_start->live_count, 1,
                                   memory_order_relaxed);
    }
    tv_proc_wrapper* wrapper = NULL;
    if (!fire_and_forget) {
        wrapper = proc_wrapper_alloc_init(core, child);
        if (TV_UNLIKELY(!wrapper)) {
            if (rt_start)
                atomic_fetch_sub_explicit(&rt_start->live_count, 1,
                                           memory_order_relaxed);
            if (child->parent)
                tv_process_release_parent(rt_start, core->current_worker,
                                          child->parent);
            if (tv_ps_claim_destroy(&child->packed_state))
                tv_process_destroy(rt_start, (struct tv_worker*)core->current_worker,
                                   child);
            return NULL;
        }
        TV_STAT_INC((tv_runtime*)core->runtime, wrappers_allocated);
    } else {
        child->wrapper = NULL;
    }
    tv_scheduler_submit_local_spawn(w, child);
    return wrapper;
}





static inline tv_string* fb_str_cat(tv_core* core, tv_string* lhs,
                                    const void* rhs_data, size_t rhs_len,
                                    uint64_t rhs_char_count) {
    tv_gc* gc = core->gc;
    uint64_t lhs_len = lhs->len;
    uint64_t new_len = lhs_len + rhs_len;
    uint64_t new_cc = lhs->char_count + rhs_char_count;
    tv_string* res;
    /* Not interned (see tv_str_intern_finish): allocate and copy each side once. */
    res = (tv_string*)tv_gc_alloc(gc, sizeof(tv_string) + new_len + 1, TV_OBJ_STRING);
    if (!res) return NULL;
    res->len = new_len;
    res->char_count = new_cc;
    res->data = (uint8_t*)(res + 1);
    if (lhs_len > 0) memcpy(res->data, lhs->data, lhs_len);
    if (rhs_len > 0) memcpy(res->data + lhs_len, rhs_data, rhs_len);
    res->data[new_len] = '\0';
    res->hash = 0;
    return res;
}

static int asm_fallback_exec(tv_core* core);

/* The guard's work at the operations that give data to a process or change an array's length.
 * Reached only when the guard is on: from the assembly engine's fallback, and around each
 * instruction the C interpreter runs. */
/* A function that starts no process, and calls only functions that start none. Kept per function:
 * 1 yes, 2 no. A call back into a function being judged counts as yes for that judgement only. */
static _Atomic(uint8_t*) guard_fn_memo;
static int guard_fn_assumed;
static __attribute__((noinline, cold)) int guard_fn_starts_nothing(const tv_loaded_program* prog, uint32_t fi, uint32_t* stack, int depth) {
    if (fi >= prog->num_functions || depth >= 16) return 0;
    uint8_t* memo = atomic_load_explicit(&guard_fn_memo, memory_order_acquire);
    if (memo && memo[fi]) return memo[fi] == 1;
    for (int k = 0; k < depth; k++) if (stack[k] == fi) { guard_fn_assumed++; return 1; }
    const tv_loaded_function* fn = &prog->functions[fi];
    stack[depth] = fi;
    int before = guard_fn_assumed, ok = 1;
    for (uint32_t j = 0; j < fn->code_size && ok; j++) {
        uint32_t w = fn->base[j];
        switch (w & 0xFF) {
        case PROC_SPAWN: case PROC_SPAWN_CL: case SHARED_SPAWN:
        case FS_CALL_R: case FS_CALL_CL: case CLOSURE_CALL:
        case CORO_CALL: case CORO_ALLOC: case CORO_ALLOC_FROM: case CORO_FN_ALLOC:
            ok = 0; break;
        case FS_CALL: {
            uint16_t d = bc_d(w);
            ok = d <= fn->const_pool_slots && guard_fn_starts_nothing(prog, fn->base[-(int32_t)d], stack, depth + 1);
            break;
        }
        default: break;
        }
    }
    if (memo) { if (!ok) memo[fi] = 2; else if (guard_fn_assumed == before || depth == 0) memo[fi] = 1; }
    return ok;
}
static _Atomic uintptr_t guard_fn_seen[64];      /* the answer for the functions asked about last */
static __attribute__((noinline, cold)) int guard_starts_nothing_slow(tv_core* core) {
    static tv_mutex_t mu; static _Atomic int mu_init;
    tv_loaded_program* prog = core->program;
    uintptr_t key = (uintptr_t)core->code;
    int expect = 0;
    if (atomic_compare_exchange_strong(&mu_init, &expect, 1)) { tv_mutex_init(&mu); atomic_store(&mu_init, 2); }
    while (atomic_load(&mu_init) != 2) tv_cpu_pause();
    uint32_t fi = prog->num_functions;
    for (uint32_t i = 0; i < prog->num_functions; i++) if ((uint32_t*)prog->functions[i].base == (uint32_t*)core->code) { fi = i; break; }
    if (fi == prog->num_functions) return 0;
    tv_mutex_lock(&mu);
    if (!atomic_load_explicit(&guard_fn_memo, memory_order_acquire)) atomic_store_explicit(&guard_fn_memo, (uint8_t*)calloc(prog->num_functions ? prog->num_functions : 1, 1), memory_order_release);
    uint32_t stack[16];
    int ok = guard_fn_starts_nothing(prog, fi, stack, 0);
    tv_mutex_unlock(&mu);
    atomic_store_explicit(&guard_fn_seen[(key >> 4) & 63], key | (uintptr_t)(ok != 0), memory_order_relaxed);
    return ok;
}
static inline int guard_starts_nothing(tv_core* core) {
    uintptr_t key = (uintptr_t)core->code;
    uintptr_t v = atomic_load_explicit(&guard_fn_seen[(key >> 4) & 63], memory_order_relaxed);
    if ((v & ~(uintptr_t)1) == key) return (int)(v & 1);
    return guard_starts_nothing_slow(core);
}

/* A child started without marks: its parent is noted, for the case that the parent ends first. */
static inline void guard_unmarked(tv_core* core, tv_process* child) {
#ifdef TV_GUARD_STATS
    if (TV_UNLIKELY(tv_guard_stats_on)) tv_guard_count_fused(child->guard_nroots);
#endif
    if (child->guard_nroots && core->owner_process) tv_guard_bare_add((tv_process*)core->owner_process, child);
}

/* The owner first: the header of an object of another heap is not read here. Its owner's collector
 * writes the byte that holds the type. Such an object is noted whatever it is; the give looks at it. */
void tv_guard_note_arg(tv_core* core, tv_process* child, void* root) {
    if (!child || !root) return;
    int cage = tvgc_in_cage(root);
    if (!cage && !tvgc_in_huge(root)) return;
    int own = cage ? atomic_load_explicit(&((tvgc_arena*)tvgc_arena_of(root))->owner, memory_order_relaxed) == (void*)core->gc
                   : tvgc_huge_find(&core->gc->huge, root) != NULL;
    if (own && ((tv_obj_header*)root)->type == TV_OBJ_STRING) return;
    if (child->guard_nroots < child->guard_roots_cap) child->guard_roots[child->guard_nroots++] = root;
    else tv_guard_pend(child, root);
}

typedef struct { uint32_t* pc; uint8_t op, a, b, c; void* saved; } guard_step;
static void guard_before(tv_core* core, uint32_t* pc, guard_step* g) {
    uint32_t inst = *pc;
    g->pc = pc; g->op = inst & 0xFF; g->a = bc_a(inst); g->b = bc_b(inst); g->c = bc_c(inst); g->saved = NULL;
    tv_reg* R = core->base;
    switch (g->op) {
    case PROC_SET_ARG_PTR:                   /* only noted here; the marks are placed at the start */
        tv_guard_note_arg(core, (tv_process*)R[g->a].ptr, (void*)R[g->b].ptr);
        break;
    case PROC_START: {
        tv_process* child = (tv_process*)R[g->a].ptr;
        if (child && (bc_d(inst) & 4)) child->guard_plain = 1;
        if (!child || !child->guard_nroots) break;
        /* a starter that is itself run in place acts for its blocked parent and may have put its own
         * objects into that one's heap: its children get marks */
        if ((bc_d(inst) & 2) && !(core->owner_process && ((tv_process*)core->owner_process)->guard_inplace_of)) { if (child) guard_unmarked(core, child); }
        else tv_guard_start(core, child, pc + 1);
        break;
    }
    case PROC_RUN_AWAIT: {                    /* run in place: no marks if the child starts no process */
        tv_process* child = (tv_process*)R[g->a].ptr;
        if (child) child->guard_inplace_of = (tv_process*)core->owner_process;
        if (child && (pc[1] & 0xFF) == PROC_GET_RET_PTR && bc_c(pc[1])) child->guard_plain = 1;   /* the compiler's word rides on the GET_RET that follows */
        if (child && child->guard_nroots) { if (guard_starts_nothing(&child->core)) guard_unmarked(core, child); else tv_guard_start(core, child, pc + 1); }
        break;
    }
    case PROC_SPAWN_CL: case PROC_GET_RET_PTR: g->saved = (void*)R[g->b].ptr; break;
    case SHARED_SPAWN: g->saved = (void*)R[g->c].ptr; break;
    default: break;
    }
}
static void guard_after(tv_core* core, const guard_step* g, int done) {
    if (!done || !g->saved) return;
    tv_reg* R = core->base;
    switch (g->op) {
    case PROC_SPAWN_CL: tv_guard_pend((tv_process*)R[g->a].ptr, g->saved); break;
    case PROC_GET_RET_PTR:
        if (((tv_proc_wrapper*)g->saved)->result_is_ptr) tv_guard_result(core, (void*)R[g->a].ptr, g->pc + 1, g->saved, ((tv_proc_wrapper*)g->saved)->guard_pure);
        break;
    case SHARED_SPAWN:
        if (R[g->a].ptr) tv_san_share_owner(core, (tv_proc_wrapper*)R[g->a].ptr, g->saved, g->pc + 1);
        break;
    default: break;
    }
}

/* The C interpreter under the guard. It runs as it does without the guard, checks a change of an
 * array's length in its own handlers, and stops before a spawn or an await: that one instruction
 * then runs alone, with the guard's work before and after it.
 * A run that blocks has published the process inside the instruction: another worker may be
 * running it when tv_core_run returns. So both flags are set before each run and the core is not
 * touched after one, unless the return code says the process is still this thread's. */
int tv_guard_run_c(tv_core* core) {
    for (;;) {
        core->single_step = 0;
        core->guard_bounce = 1;
        int rc = tv_core_run(core);
        if (rc != TV_GUARD_STEP) return rc;
        guard_step g;
        guard_before(core, core->resume_pc, &g);
        core->guard_bounce = 0;
        core->single_step = 1;
        rc = tv_core_run(core);
        if (rc != TV_SINGLE_STEP && rc != TV_RUN_OK) return rc;
        guard_after(core, &g, 1);
        if (rc != TV_SINGLE_STEP) return rc;
    }
}

/* A child that its parent runs in place (PROC_RUN_AWAIT). One whose function holds no call, no
 * spawn or await and no operation that changes an array's length has nothing for the guard to do,
 * and runs in the C interpreter as it does without the guard. */
static int guard_simple_child(tv_core* core) {
    static _Atomic uintptr_t seen[64];
    uintptr_t key = (uintptr_t)core->code;
    _Atomic uintptr_t* slot = &seen[(key >> 4) & 63];
    uintptr_t v = atomic_load_explicit(slot, memory_order_relaxed);
    if ((v & ~(uintptr_t)1) == key) return (int)(v & 1);
    tv_loaded_program* prog = core->program;
    int simple = 0;
    for (uint32_t i = 0; i < prog->num_functions; i++) {
        const tv_loaded_function* fn = &prog->functions[i];
        if ((uint32_t*)fn->base != (uint32_t*)core->code) continue;
        simple = 1;
        for (uint32_t j = 0; j < fn->code_size && simple; j++)
            switch (fn->base[j] & 0xFF) {
            case ARRAY_PUSH: case ARRAY_POP: case ARRAY_INSERT: case ARRAY_REMOVE:
            case FS_CALL: case FS_CALL_R: case FS_CALL_CL: case CLOSURE_CALL: case CORO_CALL:
            case PROC_SPAWN: case PROC_SPAWN_CL: case SHARED_SPAWN:
            case PROC_AWAIT: case PROC_TRY_AWAIT: case PROC_RUN_AWAIT: case PROC_GET_RET_PTR:
                simple = 0; break;
            default: break;
            }
        break;
    }
    atomic_store_explicit(slot, key | (uintptr_t)simple, memory_order_relaxed);
    return simple;
}
int tv_guard_run_child(tv_core* core) {
    static _Atomic int use_asm = -1;                 /* workers run children in place at once: every one may set it, to the same value */
    int ua = atomic_load_explicit(&use_asm, memory_order_relaxed);
    if (ua < 0) {
        ua = TV_ENABLE_JIT && tv_env_first("TV_NO_ASM") != '1';
        atomic_store_explicit(&use_asm, ua, memory_order_relaxed);
    }
    if (guard_simple_child(core)) { core->single_step = 0; core->guard_bounce = 0; return tv_core_run(core); }
    return ua ? tv_core_run_asm(core) : tv_guard_run_c(core);
}

static int asm_fallback_exec(tv_core* core) {
#ifdef TV_ASM_COUNTERS
    if (asm_diag_enabled) {
        atomic_fetch_add(&fallback_total_count, 1);
        if (core->resume_pc)
            atomic_fetch_add_explicit(&fallback_by_op[*core->resume_pc & 0xFF], 1, memory_order_relaxed);
    }
#endif

    uint32_t* pc = core->resume_pc;
    if (!pc) return TV_RUN_ERROR;

    uint32_t inst = *pc++;
    uint8_t op = inst & 0xFF;
    uint8_t a = (inst >> 8) & 0xFF;
    uint8_t b = (inst >> 24) & 0xFF;
    uint8_t c = (inst >> 16) & 0xFF;
    uint16_t d = (inst >> 16) & 0xFFFF;

    tv_loaded_program* prog = core->program;
    tv_reg* R = core->base;

    switch (op) {


    case FFI_CALL_D: {
#ifdef TV_ASM_COUNTERS
        if (asm_diag_enabled) atomic_fetch_add(&fallback_ffi_call_count, 1);
#endif
        core->gc_saved_pc = pc - 1;

        if (d < prog->ffi_table_count) {
            tv_ffi_entry* e = &prog->ffi_table[d];
            uint8_t window = e->nargs > e->nrets ? e->nargs : e->nrets;
            /* The assembler's fast path hands these shapes here before calling
             * the function: a blocking flag, more results than arguments, or a
             * window past register 255. They get what the C interpreter does. */
            if ((e->flags & TVFFI_SIG_FLAG_BLOCKING) || e->nrets > e->nargs
                    || (uint16_t)a + window > 256) {
                if (__builtin_expect((uint16_t)a + window > 256, 0)) {
                    fprintf(stderr,
                            "typev: FFI_CALL_D fallback: register window overflow A=%u, window=%u\n",
                            a, window);
                    return TV_RUN_ERROR;
                }
                for (uint8_t i = e->nargs; i < e->nrets; i++) {
                    R[a + i].u64 = 0;
                }
                core->ffi_base = a;
                if (__builtin_expect(!e->fn, 0)) {
                    fprintf(stderr,
                            "typev: FFI_CALL_D fallback: unresolved function at ffi_table[%u]\n",
                            d);
                    return TV_RUN_ERROR;
                }
                if ((e->flags & TVFFI_SIG_FLAG_BLOCKING) && core->runtime) {
                    tv_runtime* rt = (tv_runtime*)core->runtime;
                    if (rt->io_pool) {
                        tv_check_pending_adoption(core);
                        core->resume_pc = pc;
                        tv_process* proc = (tv_process*)core->owner_process;
                        if (!tv_ps_park(&proc->packed_state, TV_PROC_WAITING_IO)) {
                            if (proc->error_code == TV_ERR_NONE)
                                if (proc->error_code == TV_ERR_NONE) proc->error_code = TV_ERR_LINK_CASCADE;
                            proc->result_is_ptr = 0;
                            proc->result_is_null = 0;
                            proc->result.u64 = 0;
                            return TV_RUN_ERROR;
                        }
                        if (tv_io_pool_submit(rt->io_pool, proc, e->fn) == 0)
                            return TV_BLOCKED;
                        tv_ps_unpark_self(&proc->packed_state, TV_PROC_RUNNING);
                    }
                }
                e->fn(core, &R[a]);
                /* no early break: a request the function raised parks below,
                 * exactly as it does after the fast path */
                if (!core->io_request_pending) break;
            }
        }

        if (__builtin_expect(core->io_request_pending, 1)) {
            uint8_t raised = core->io_request_pending;
            core->io_request_pending = 0;
            if (raised == TV_FFI_FAILED) return TV_RUN_ERROR;
            if (!core->runtime || !core->current_worker) {
                fprintf(stderr, "typev: FFI_CALL_D fallback: io_request_pending but no runtime/worker\n");
                return TV_RUN_ERROR;
            }
            tv_check_pending_adoption(core);
#if TV_IO_COMPLETION_BASED
            core->resume_pc = pc;
#else
            if (core->io_req.fd_kind == TV_FD_FILE ||
                core->io_req.fd_kind == TV_FD_TIMER) {
                core->resume_pc = pc;
                core->io_req.retry = 0;
            } else {
                core->resume_pc = pc - 1;
                core->io_req.retry = 1;
            }
#endif
            tv_process* proc = (tv_process*)core->owner_process;
            struct tv_worker* w = (struct tv_worker*)core->current_worker;
            int rc = tv_io_submit(w, proc, &core->io_req);
            if (rc < 0) {
                if (!(ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)) {
                    if (tv_io_refused_result(core, &R[a], d < prog->ffi_table_count ? prog->ffi_table[d].nrets : 1, core->resume_pc == pc - 1))
                        pc = pc - 1;
                    break;
                }
                return TV_RUN_ERROR;
            }
            return TV_BLOCKED;
        }
        break;
    }


    case MOD_F_RR: {
        R[a].f32 = fmodf(R[b].f32, R[c].f32);
        break;
    }
    case MOD_F_RI: {
        R[a].f32 = fmodf(R[b].f32, (float)(int8_t)c);
        break;
    }
    case MOD_D_RR: {
        R[a].f64 = fmod(R[b].f64, R[c].f64);
        break;
    }
    case MOD_D_RI: {
        R[a].f64 = fmod(R[b].f64, (double)(int8_t)c);
        break;
    }


    case EQ_S: {
        tv_string* sa = (tv_string*)R[a].ptr;
        tv_string* sb = (tv_string*)R[b].ptr;
        if (sa && sb && sa->len == sb->len &&
            (sa->len == 0 || memcmp(sa->data, sb->data, sa->len) == 0)) {
            pc++;
        }
        break;
    }
    case NE_S: {
        tv_string* sa = (tv_string*)R[a].ptr;
        tv_string* sb = (tv_string*)R[b].ptr;
        int equal = (sa && sb && sa->len == sb->len &&
                    (sa->len == 0 || memcmp(sa->data, sb->data, sa->len) == 0));
        if (!equal) pc++;
        break;
    }


    case CLASS_GET_METHOD_R: {
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint16_t slot = (uint16_t)R[c].u64;
        R[a].u64 = (slot < cls->nmethods) ? (uint64_t)cls->gmethods[slot] : 0;
        break;
    }
    case CLASS_GET_METHOD_I: {
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint16_t slot = (uint16_t)c;
        R[a].u64 = (slot < cls->nmethods) ? (uint64_t)cls->gmethods[slot] : 0;
        break;
    }


    case STRUCT_ALLOC_I: {
        core->gc_saved_pc = pc - 1;
        uint32_t shape_id = core->const_base[-(int32_t)d];
        if (shape_id < prog->num_structs) {
            tv_struct_template* tmpl = &prog->struct_shapes[shape_id].tmpl;
            int stype = ((tv_struct*)tmpl->image)->header.type;
            tv_struct* s = (tv_struct*)tv_gc_alloc(core->gc, tmpl->total_size, stype);
            if (!s) return TV_RUN_ERROR;
            memcpy((uint8_t*)s + sizeof(tv_obj_header),
                   (uint8_t*)tmpl->image + sizeof(tv_obj_header),
                   tmpl->copy_size - sizeof(tv_obj_header));
            s->data = (uint64_t*)((uint8_t*)s + tmpl->data_offset);
            memset(s->data, 0, tmpl->total_size - tmpl->data_offset);
            R[a].ptr = (uintptr_t)s;
        } else {
            tv_struct* s = (tv_struct*)tv_gc_calloc(core->gc, sizeof(tv_struct), TV_OBJ_STRUCT);
            if (!s) return TV_RUN_ERROR;
            s->shape_id = (uint16_t)shape_id;
            R[a].ptr = (uintptr_t)s;
        }
        break;
    }
    case STRUCT_ALLOC_R: {
        core->gc_saved_pc = pc - 1;
        uint32_t shape_id = (uint32_t)R[b].u64;
        if (shape_id < prog->num_structs) {
            tv_struct_template* tmpl = &prog->struct_shapes[shape_id].tmpl;
            int stype = ((tv_struct*)tmpl->image)->header.type;
            tv_struct* s = (tv_struct*)tv_gc_alloc(core->gc, tmpl->total_size, stype);
            if (!s) return TV_RUN_ERROR;
            memcpy((uint8_t*)s + sizeof(tv_obj_header),
                   (uint8_t*)tmpl->image + sizeof(tv_obj_header),
                   tmpl->copy_size - sizeof(tv_obj_header));
            s->data = (uint64_t*)((uint8_t*)s + tmpl->data_offset);
            memset(s->data, 0, tmpl->total_size - tmpl->data_offset);
            R[a].ptr = (uintptr_t)s;
        } else {
            tv_struct* s = (tv_struct*)tv_gc_calloc(core->gc, sizeof(tv_struct), TV_OBJ_STRUCT);
            if (!s) return TV_RUN_ERROR;
            s->shape_id = (uint16_t)shape_id;
            R[a].ptr = (uintptr_t)s;
        }
        break;
    }


    case ARRAY_ALLOC: {
        core->gc_saved_pc = pc - 1;
        uint64_t len = R[b].u64;
        uint8_t isptr    = c & 1;
        uint8_t esize    = (c >> 1) & 0x3F;
        uint8_t nullable = (c >> 7) & 1;
#ifdef TV_DEBUG_MAX_REG
        if (__builtin_expect(nullable && isptr, 0)) {
            fprintf(stderr, "BNT VIOLATION: ARRAY_ALLOC with nullable && isptr (pc=%p)\n",
                    (void*)(pc - 1));
            abort();
        }
#endif
        int arr_type = TV_OBJ_ARRAY + isptr;
        size_t data_size = len * esize;
        size_t nullbm_bytes = nullable ? TV_ARR_NB_BYTES(len) : 0;
        size_t total = sizeof(tv_array) + data_size + nullbm_bytes;
        int embed = (data_size > 0 && data_size <= TV_ARRAY_EMBED_MAX_DATA
                     && total <= tv_gc_max_arena_alloc(core->gc));
        tv_array* arr = (tv_array*)tv_gc_alloc(core->gc,
                            embed ? total : sizeof(tv_array), arr_type);
        if (!arr) return TV_RUN_ERROR;
        arr->header.type = arr_type;
        arr->len = len;
        arr->cap = len;
        arr->esize = esize;
        arr->ext_flags = nullable ? TV_ARRAY_EXT_NULLABLE : 0;
        arr->isptr = isptr;
        arr->nullbm = NULL;
        if (len > 0) {
            if (embed) {
                arr->data = (uint8_t*)(arr + 1);
                memset(arr->data, 0, data_size + nullbm_bytes);
                if (nullable) {
                    tv_array_embed_nullbm(arr, data_size);
                }
            } else {
                arr->data = (uint8_t*)tv_arr_data_zalloc(core->gc, data_size);
                if (TV_UNLIKELY(!arr->data)) return TV_RUN_ERROR;
                if (nullable) {
                    arr->nullbm = TV_CALLOC(1, nullbm_bytes);
                    if (TV_UNLIKELY(!arr->nullbm)) {
                        tv_arr_data_free(core->gc, arr->data, data_size);
                        arr->data = NULL;
                        return TV_RUN_ERROR;
                    }
                }
                if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr))) {
                    tv_arr_data_free(core->gc, arr->data, data_size);
                    arr->data = NULL;
                    TV_FREE(arr->nullbm);
                    arr->nullbm = NULL;
                    return TV_RUN_ERROR;
                }
            }
        } else {
            arr->data = NULL;
        }
        R[a].ptr = (uintptr_t)arr;
        break;
    }

    case ARRAY_EXTEND_R:
    case ARRAY_EXTEND_I: {
        core->gc_saved_pc = pc - 1;
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint64_t new_len = (op == ARRAY_EXTEND_R) ? R[b].u64 : (uint64_t)b;
        if (tv_asm_arr_extend(core, &R[a].u64, new_len) != 0)
            return TV_RUN_ERROR;
        break;
    }

    case ARRAY_EXTEND_V: {
        core->gc_saved_pc = pc - 1;
        if (!R[a].ptr) return TV_RUN_ERROR;
        if (tv_asm_arr_extend_v(core, &R[a].u64, R[b].u64, R[c]) != 0)
            return TV_RUN_ERROR;
        break;
    }

    case ARRAY_SLICE: {
        core->gc_saved_pc = pc - 1;
        tv_array* src = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!src)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint64_t start = R[c].u64;
        uint64_t end = R[c + 1].u64;
        if (end > src->len) end = src->len;
        if (start > end) start = end;
        uint64_t slen = end - start;
        int stype = tvgc_hdr_load(src) & TVGC_TYPE_MASK;
        size_t sdata = slen * src->esize;
        size_t snullbm_bytes = (src->ext_flags & TV_ARRAY_EXT_NULLABLE) ? TV_ARR_NB_BYTES(slen) : 0;
        size_t stotal = sizeof(tv_array) + sdata + snullbm_bytes;
        int sembed = (sdata > 0 && sdata <= TV_ARRAY_EMBED_MAX_DATA
                      && stotal <= tv_gc_max_arena_alloc(core->gc));
        tv_array* arr = (tv_array*)tv_gc_alloc(core->gc,
                            sembed ? stotal : sizeof(tv_array), stype);
        if (!arr) return TV_RUN_ERROR;
        arr->header.type = stype;
        arr->len = slen;
        arr->cap = slen;
        arr->esize = src->esize;
        arr->ext_flags = src->ext_flags & TV_ARRAY_EXT_NULLABLE;
        arr->nullbm = NULL;
        arr->isptr = src->isptr;
        if (slen > 0) {
            if (sembed) {
                arr->data = (uint8_t*)(arr + 1);
            } else {
                arr->data = (uint8_t*)tv_arr_data_alloc(core->gc, sdata);
                if (TV_UNLIKELY(!arr->data)) return TV_RUN_ERROR;
                if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr))) {
                    tv_arr_data_free(core->gc, arr->data, sdata);
                    arr->data = NULL;
                    return TV_RUN_ERROR;
                }
            }
            memcpy(arr->data, src->data + start * src->esize, sdata);
            if (snullbm_bytes) {
                if (sembed) {
                    tv_array_embed_nullbm(arr, sdata);
                } else {
                    arr->nullbm = TV_CALLOC(1, snullbm_bytes);
                    if (!arr->nullbm) return TV_RUN_ERROR;
                }
                memset(arr->nullbm, 0, snullbm_bytes);
                if (src->nullbm)
                    tv_arr_nb_copy_range(arr->nullbm, 0, src->nullbm, start, slen);
            }
            if (arr->isptr)
                tv_gc_write_barrier_ptr(core->gc, arr, NULL);
        } else {
            arr->data = NULL;
        }
        R[a].ptr = (uintptr_t)arr;
        break;
    }

    case ARRAY_EXTEND_FROM: {
        tv_array* dest = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!dest)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        tv_array* src = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!src)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint64_t start = R[c].u64;
        if (src->len > 0) {
            if (start > dest->len || src->len > dest->len - start) return TV_RUN_ERROR;
            if (TV_UNLIKELY(tvgc_hdr_load(dest) & TVGC_SHARED_BIT) && dest->isptr) tv_guard_shape(core, dest, "an array (copyFrom)", pc);
            memcpy(dest->data + start * dest->esize, src->data, src->len * src->esize);
            if (dest->isptr) {
                void** ep = (void**)(dest->data + start * dest->esize);
                for (uint64_t i = 0; i < src->len; i++)
                    if (ep[i]) tv_gc_write_barrier_ptr(core->gc, dest, ep[i]);
            }
            if (dest->nullbm) {
                if (src->nullbm)
                    tv_arr_nb_copy_range(dest->nullbm, start, src->nullbm, 0, src->len);
                else
                    for (uint64_t i = 0; i < src->len; i++)
                        TV_ARR_NB_CLR(dest, start + i);
            }
        }
        break;
    }


    case CLOSURE_ALLOC: {
        core->gc_saved_pc = pc - 1;
        uint32_t func_idx = core->const_base[-(int32_t)d];
        uint32_t packed   = core->const_base[-(int32_t)(d + 1)];
        uint8_t  env_size = packed & 0xFF;
        uint8_t  offset   = (packed >> 8) & 0xFF;
        if (func_idx >= prog->num_functions) return TV_RUN_ERROR;
        tv_loaded_function* fn = &prog->functions[func_idx];
        size_t env_cap = env_size > 0 ? env_size : 1;
        size_t ptrf_size = (env_cap + 7) / 8;
        size_t upbm_size = (env_cap + 7) / 8;
        size_t alloc_size = sizeof(tv_closure) + env_cap * sizeof(tv_reg) + ptrf_size + upbm_size;
        tv_closure* cl = (tv_closure*)tv_gc_calloc(core->gc, alloc_size, TV_OBJ_CLOSURE);
        if (!cl) return TV_RUN_ERROR;
        cl->faddr = (uintptr_t*)fn->base;
        cl->func_index = (uint16_t)func_idx;
        cl->envsize = env_size;
        cl->offset = offset;
        cl->ups = (tv_reg*)((uint8_t*)cl + sizeof(tv_closure));
        cl->ptrf = (uint8_t*)cl + sizeof(tv_closure) + env_cap * sizeof(tv_reg);
        cl->upbm = cl->ptrf + ptrf_size;
        R[a].ptr = (uintptr_t)cl;
        break;
    }

    case CLOSURE_PUSH_ENV_PTR: {
        tv_closure* cl = (tv_closure*)R[a].ptr;
        if (TV_UNLIKELY(!cl)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        cl->ups[cl->envcounter].ptr = R[b].ptr;
        TV_CLOSURE_UPVAL_SET_PTR(cl->ptrf, cl->envcounter);
        cl->envcounter++;
        tv_gc_write_barrier_ptr(core->gc, cl, (void*)R[b].ptr);
        break;
    }

    case CLOSURE_CALL: {
        fprintf(stderr, "typev: CLOSURE_CALL is a dead opcode (use FS_CALL_CL)\n");
        return TV_RUN_ERROR;
    }


    case CORO_ALLOC: {
        core->gc_saved_pc = pc - 1;
        uint32_t func_idx = core->const_base[-(int32_t)d];
        if (func_idx >= prog->num_functions) return TV_RUN_ERROR;
        tv_loaded_function* fn = &prog->functions[func_idx];
        tv_coroutine* coro = (tv_coroutine*)tv_gc_calloc(core->gc,
                                sizeof(tv_coroutine), TV_OBJ_COROUTINE);
        if (!coro) return TV_RUN_ERROR;
        coro->entry_base = fn->base;
        coro->entry_max_reg = fn->max_reg;
        tv_regfile_init(&coro->regfile, 256, prog->has_bnt);
        coro->current_max_reg = fn->max_reg;
        coro->current_func_idx = (uint16_t)func_idx;
        coro->saved_kbase = TV_FN_KBASE(prog, fn);
        coro->ip = (uint64_t)(uintptr_t)fn->base;
        coro->state = TV_COROUTINE_CREATED;
        if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, coro))) {
            tv_regfile_free(&coro->regfile);
            return TV_RUN_ERROR;
        }
        R[a].ptr = (uintptr_t)coro;
        break;
    }

    case CORO_ALLOC_FROM: {
        core->gc_saved_pc = pc - 1;
        tv_closure* cl = (tv_closure*)R[b].ptr;
        if (TV_UNLIKELY(!cl)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        tv_coroutine* coro = (tv_coroutine*)tv_gc_calloc(core->gc,
                                sizeof(tv_coroutine), TV_OBJ_COROUTINE);
        if (!coro) return TV_RUN_ERROR;
        coro->entry_base = (uint32_t*)cl->faddr;
        coro->entry_max_reg = prog->functions[cl->func_index].max_reg;
        tv_regfile_init(&coro->regfile, 256, prog->has_bnt);
        coro->current_max_reg = coro->entry_max_reg;
        coro->current_func_idx = cl->func_index;
        coro->saved_kbase = TV_FN_KBASE(prog, &prog->functions[cl->func_index]);
        coro->closure = cl;
        coro->ip = (uint64_t)(uintptr_t)cl->faddr;
        coro->state = TV_COROUTINE_CREATED;
        if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, coro))) {
            tv_regfile_free(&coro->regfile);
            return TV_RUN_ERROR;
        }
        R[a].ptr = (uintptr_t)coro;
        break;
    }

    case CORO_RETURN: {
        tv_coroutine* coro = (tv_coroutine*)((char*)core->active_regfile - offsetof(tv_coroutine, regfile));
        coro->state = TV_COROUTINE_FINISHED;
        coro->ip = (uint64_t)(uintptr_t)pc;
        coro->base_index       = (uint32_t)(core->base - core->active_regfile->regs);
        coro->current_max_reg  = core->current_max_reg;
        coro->current_func_idx = core->current_func_idx;
        coro->saved_kbase      = core->const_base;
        core->active_regfile   = coro->saved_caller_regfile;
        core->bnt_null_bits_cache = coro->saved_caller_regfile->null_bits;
        core->current_max_reg  = coro->saved_caller_max_reg;
        core->current_func_idx = coro->saved_caller_func_idx;
        core->base             = &core->active_regfile->regs[coro->saved_caller_base_index];
        core->const_base       = TV_FN_KBASE(prog, &prog->functions[core->current_func_idx]);
        core->resume_pc        = coro->saved_caller_pc;
        core->activeCoroutine  = coro;
        return 0;
    }

    case CORO_RESET: {
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        if (coro->closure) {
            coro->ip = (uint64_t)(uintptr_t)coro->closure->faddr;
            coro->current_func_idx = coro->closure->func_index;
            coro->saved_kbase = TV_FN_KBASE(core->program, &core->program->functions[coro->closure->func_index]);
        } else {
            coro->ip = (uint64_t)(uintptr_t)coro->entry_base;
            coro->saved_kbase = TV_KBASE_FOR_CODE(core->program, coro->entry_base);
        }
        coro->state = TV_COROUTINE_CREATED;
        coro->base_index = 0;
        coro->current_max_reg = coro->entry_max_reg;
        if (coro->regfile.null_bits) {
            memset(coro->regfile.null_bits, 0,
                   TV_NB_WORDS(coro->regfile.capacity + TV_STACK_EXTRA) * sizeof(uint64_t));
        }
        break;
    }

    case CORO_FINISH: {
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        coro->state = TV_COROUTINE_FINISHED;
        break;
    }

    case CORO_FN_ALLOC: {
        tv_coroutine* coro = (tv_coroutine*)R[a].ptr;
        break;
    }


    case STR_EALLOC: {
        R[a].ptr = (uintptr_t)prog->empty_literal;
        break;
    }

    case STR_ALLOC: {
        core->gc_saved_pc = pc - 1;
        uint32_t str_idx = core->const_base[-(int32_t)d];
        if (str_idx >= prog->num_strings) return TV_RUN_ERROR;
        tv_string* str = (tv_string*)tv_op_str_alloc(core, str_idx);
        if (!str) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)str;
        break;
    }

    case STR_BALLOC: {
        core->gc_saved_pc = pc - 1;
        tv_array* arr = (tv_array*)R[b].ptr;
        tv_string* str;
        if (tv_str_from_bytes(core->gc, arr ? arr->data : NULL, arr ? arr->len : 0, c, &str) < 0)
            return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)str;
        break;
    }

    case STR_OP: {
        core->gc_saved_pc = pc - 1;
        uint8_t mode = a >> 6;
        uint8_t sub  = a & 0x3F;
        if (mode == 0 && sub == STR_SUB_MESSAGE_COPY) {
            if (tv_message_copy(core, b, c) < 0) return TV_RUN_ERROR;
        } else if (mode == 0) {
            tv_string* src = (tv_string*)R[c].ptr;
            if (TV_UNLIKELY(!src)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
            if (tv_str_unary_dispatch(core, sub, b, src) < 0)
                return TV_RUN_ERROR;
        } else {
            tv_string* str = (tv_string*)R[b].ptr;
            if (TV_UNLIKELY(!str)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
            tv_reg arg;
            if (mode == 1) {
                arg = R[c];
            } else if (mode == 2) {
                arg.u64 = (uint64_t)c;
            } else {
                uint32_t str_idx = core->const_base[-(int32_t)(uint16_t)c];
                tv_loaded_string* ls = &prog->strings[str_idx];
                arg.ptr = (uintptr_t)ls;
            }
            if (tv_str_binary_dispatch(core, sub, b, str, arg, mode) < 0)
                return TV_RUN_ERROR;
        }
        break;
    }


    case STR_CAT_S_R: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        tv_string* rhs = (tv_string*)R[c].ptr;
        if (TV_UNLIKELY(!rhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        tv_string* res = fb_str_cat(core, lhs, rhs->data, rhs->len, rhs->char_count);
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_S_K: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint32_t str_idx = core->const_base[-(int32_t)(uint16_t)c];
        if (str_idx >= prog->num_strings) return TV_RUN_ERROR;
        tv_loaded_string* rhs = &prog->strings[str_idx];
        tv_string* res = fb_str_cat(core, lhs, rhs->data, rhs->length,
                            tv_utf8_codepoint_count((const uint8_t*)rhs->data, rhs->length));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_I_R: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        char buf[24];
        char* end = itoa_i64_yy(R[c].i64, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_I_K: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        int32_t val = (int32_t)core->const_base[-(int32_t)(uint16_t)c];
        char buf[12];
        char* end = itoa_i32_yy(val, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_U_R: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        char buf[24];
        char* end = itoa_u64_yy(R[c].u64, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_U_K: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint32_t val = core->const_base[-(int32_t)(uint16_t)c];
        char buf[12];
        char* end = itoa_u32_yy(val, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_F_R: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        char buf[32];
        char* end = yy_double_to_string((double)R[c].f32, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_F_K: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint32_t raw = core->const_base[-(int32_t)(uint16_t)c];
        float fval;
        memcpy(&fval, &raw, sizeof(float));
        char buf[32];
        char* end = yy_double_to_string((double)fval, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_D_R: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        char buf[32];
        char* end = yy_double_to_string(R[c].f64, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_D_K: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint64_t raw64 = get_constant_64(core->const_base, (uint16_t)c);
        double dval;
        memcpy(&dval, &raw64, sizeof(double));
        char buf[32];
        char* end = yy_double_to_string(dval, buf);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)(end - buf), (size_t)(end - buf));
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }
    case STR_CAT_PTR_R: {
        core->gc_saved_pc = pc - 1;
        tv_string* lhs = (tv_string*)R[b].ptr;
        if (TV_UNLIKELY(!lhs)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "0x%"PRIx64, (uint64_t)R[c].ptr);
        tv_string* res = fb_str_cat(core, lhs, buf, (size_t)n, (uint64_t)n);
        if (!res) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)res;
        break;
    }


    case FFI_CLOSE: {
        break;
    }

    case THROW: {
        tv_op_throw(core, (void*)R[a].ptr, b);
        return TV_RUN_ERROR;
    }


    case PROC_NOTIFY: {
        tv_process* self = (tv_process*)core->owner_process;
        tv_proc_wrapper* w = (tv_proc_wrapper*)R[a].ptr;
        tv_channel* tx = (tv_channel*)R[b].ptr;
        R[c].u64 = (uint64_t)(uint32_t)tv_proc_notify(
            self, w, tx, (tv_runtime*)core->runtime);
        break;
    }

    case IMG_ALLOC: {
        void* im = tv_op_image_alloc(core, d);
        if (!im) return TV_RUN_ERROR;
        R[a].ptr = (uintptr_t)im;
        break;
    }

    case IMG_PUSH: {
        tv_regfile* rf = core->active_regfile;
        int is_null = rf && rf->null_bits && TV_NB_GET(rf, (uint32_t)(core->base - rf->regs) + b);
        if (!tv_op_image_push((void*)R[a].ptr, R[b], is_null)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        break;
    }

    case MB_POST: {
        const uint32_t* words = pc;
        pc += 1 + (c + 3) / 4;                           /* past the const index and the capture words */
        core->resume_pc = pc;
        int st = tv_op_mb_post(core, words, a, b, c);
        if (st == TV_CHAN_BLOCKED) return TV_BLOCKED;
        if (st == TV_CHAN_KILLED) {
            if (((tv_process*)core->owner_process)->error_code == TV_ERR_NONE) ((tv_process*)core->owner_process)->error_code = TV_ERR_LINK_CASCADE;
            return TV_RUN_ERROR;
        }
        if (st < 0) return TV_RUN_ERROR;
        R[b].u64 = (uint64_t)(uint32_t)st;
        break;
    }

    case SERVE: {
        uint32_t* next = NULL;
        int rc = tv_op_serve(core, pc - 1, &next);
        if (rc == TV_BLOCKED || rc == TV_PREEMPT) return rc;
        if (rc != 0) return TV_RUN_ERROR;
        core->resume_pc = next;                          /* the asm reloads the frame from core */
        return 0;
    }

    case SHARED_SPAWN: {
        uint32_t flags = *pc++;
        core->gc_saved_pc = pc - 2;
        void* thunk = (void*)R[c].ptr;
        R[a].ptr = 0;
        void* w = tv_op_shared_spawn(core, (tv_channel*)R[b].ptr, thunk, (int)(flags & 1));
        if (!w) { fprintf(stderr, "typev: SHARED_SPAWN failed (out of memory)\n"); return TV_RUN_ERROR; }
        R[a].ptr = (uintptr_t)w;
        if (tv_guard_on) tv_san_share_owner(core, (tv_proc_wrapper*)w, thunk, pc - 1);
        break;
    }

    case ASK: {
        uint32_t* next = NULL;
        int rc = tv_op_ask(core, pc - 1, &next);
        if (rc == TV_BLOCKED) return TV_BLOCKED;
        if (rc != 0) return TV_RUN_ERROR;
        core->resume_pc = next;
        return 0;
    }

    case CLOSE_ON_DROP: {
        if (!tv_op_close_on_drop(core, (void*)R[a].ptr, (tv_channel*)R[b].ptr)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        break;
    }

    case ASK_TOKEN: {
        R[a].u64 = tv_op_ask_token(core);
        break;
    }

    case ASK_REPLY: {
        uint32_t nb = 0;
        if (c == 1) {
            tv_regfile* rf = core->active_regfile;
            int is_null = rf && rf->null_bits && TV_NB_GET(rf, (uint32_t)(core->base - rf->regs) + b);
            nb = is_null ? TV_CHAN_NB_NULL : TV_CHAN_NB_PRESENT;
        }
        tv_op_ask_reply(core, R[a].u64, R[b], nb, c);
        break;
    }

    case ASK_WAIT: {
        core->resume_pc = pc;
        int rc = tv_op_ask_wait(core, R[a].u64, b, R[c].u64);
        if (rc == 2) return TV_BLOCKED;
        if (rc < 0) return TV_RUN_ERROR;
        core->resume_pc = NULL;
        break;
    }

    case PROC_GET_ERR: {
        core->gc_saved_pc = pc - 1;
        tv_proc_wrapper* w = (tv_proc_wrapper*)R[a].ptr;
        int ended = atomic_load_explicit(&w->state, memory_order_acquire)
                    == TV_PROC_WRAPPER_COMPLETED;
        R[b].u64 = ended ? (uint64_t)w->error_code : 0;
        R[c].ptr = (ended && w->error_msg)
                 ? (uintptr_t)tv_string_new_copy(core, w->error_msg, w->error_msg_len)
                 : 0;
        break;
    }

    case PROC_PID: {
        tv_proc_wrapper* w = (tv_proc_wrapper*)R[b].ptr;
        R[a].u64 = w ? w->public_pid : 0;
        break;
    }


    case CHAN_NEW: {
        R[a].ptr = (uintptr_t)tv_asm_chan_new(core, R[b].u64, c);
        break;
    }

    case CHAN_SEND: {
        tv_channel* ch = (tv_channel*)R[a].ptr;
        tv_process* this_proc = (tv_process*)core->owner_process;
        core->resume_pc = pc;
        int status = tv_channel_send(ch, this_proc, R[c], 0, b);
        if (status == TV_CHAN_BLOCKED) return TV_BLOCKED;
        if (status == TV_CHAN_KILLED) {
            if (this_proc->error_code == TV_ERR_NONE) this_proc->error_code = TV_ERR_LINK_CASCADE;
            return TV_RUN_ERROR;
        }
        R[b].u64 = (uint64_t)(uint32_t)status;
        break;
    }

    case CHAN_RECV: {
        tv_channel* ch = (tv_channel*)R[b].ptr;
        tv_process* this_proc = (tv_process*)core->owner_process;
        core->resume_pc = pc;
        int status = tv_channel_recv(ch, this_proc, a, c);
        if (status == TV_CHAN_BLOCKED) return TV_BLOCKED;
        if (status == TV_CHAN_KILLED) {
            if (this_proc->error_code == TV_ERR_NONE) this_proc->error_code = TV_ERR_LINK_CASCADE;
            return TV_RUN_ERROR;
        }
        R[c].u64 = (uint64_t)(uint32_t)status;
        break;
    }

    case CHAN_CLOSE: {
        tv_check_pending_adoption(core);
        tv_asm_chan_close(core, a);
        break;
    }

    case CHAN_TRY_RECV: {
        if (tv_asm_chan_try_recv(core, a, b, c) < 0) return TV_RUN_ERROR;
        break;
    }

    case CHAN_TRY_SEND: {
        tv_asm_chan_try_send(core, a, b, c);
        break;
    }


    case REACTOR_WAIT: {
        int fd = (int)R[a].i64;
        if (!core->runtime || !core->current_worker) return TV_RUN_ERROR;
        tv_check_pending_adoption(core);
        core->resume_pc = pc;
        tv_process* proc = (tv_process*)core->owner_process;
        struct tv_worker* w = (struct tv_worker*)core->current_worker;
        proc->core.io_req.result_type = TV_IO_RES_NONE;
        proc->core.io_req.status_type = TV_IO_RES_NONE;
        tv_io_request poll_req = {0};
        poll_req.op = (c == 0) ? TV_IO_OP_POLL_READ : TV_IO_OP_POLL_WRITE;
        poll_req.fd = fd;
        poll_req.result_type = TV_IO_RES_NONE;
        poll_req.status_type = 0xFF;
        poll_req.fd_kind = TV_FD_SOCKET;
        int rc = tv_io_submit(w, proc, &poll_req);
        if (rc < 0) {
            /* Same distinction the FFI submit above makes: a refusal can mean
               the process is dying, not that the descriptor is ready. */
            if (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)
                return TV_RUN_ERROR;
            R[b].i32 = 1;
            break;
        }
        return TV_BLOCKED;
    }


    case ARRAY_PUSH: {
        /* Same body as the interpreter's ARRAY_PUSH; in the fallback set so a
         * push does not single-step the whole interpreter (it was the only
         * opcode the JSON handler sent there: several per request). */
        core->gc_saved_pc = pc - 1;
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint8_t esize = arr->esize;
        uint64_t len = arr->len;
        uint64_t cap = arr->cap;
        if (TV_UNLIKELY(tvgc_hdr_load(arr) & TVGC_SHARED_BIT)) {
            if (len >= cap) { if (tv_guard_num_quick(core, arr, 1, R[b].u64, NULL) || tv_guard_push(core, arr, R[b].u64, pc)) break; }     /* made in place: the array stays frozen */
            else if (arr->isptr) tv_guard_shape(core, arr, "an object (a reference stored into it)", pc);
            cap = arr->cap;
        }
        if (__builtin_expect(len >= cap, 0)) {
            uint64_t new_cap = cap ? cap * 2 : 8;
            size_t new_size = new_cap * esize;
            int was_embedded = tv_array_data_is_embedded(arr);
            uint8_t* new_data = (uint8_t*)tv_arr_data_alloc(core->gc, new_size);
            if (!new_data) { fprintf(stderr, "typev: ARRAY_PUSH out of memory\n"); return TV_RUN_ERROR; }
            uint8_t* new_nullbm = NULL;
            if (arr->ext_flags & TV_ARRAY_EXT_NULLABLE) {
                new_nullbm = TV_CALLOC(1, TV_ARR_NB_BYTES(new_cap));
                if (!new_nullbm) {
                    tv_arr_data_free(core->gc, new_data, new_size);
                    fprintf(stderr, "typev: ARRAY_PUSH nullbm out of memory\n"); return TV_RUN_ERROR;
                }
                if (arr->nullbm)
                    memcpy(new_nullbm, arr->nullbm, TV_ARR_NB_BYTES(cap));
            }
            if (arr->data && len > 0)
                memcpy(new_data, arr->data, len * esize);
            if ((was_embedded || arr->data == NULL) &&
                TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr))) {
                tv_arr_data_free(core->gc, new_data, new_size);
                TV_FREE(new_nullbm);
                fprintf(stderr, "typev: ARRAY_PUSH finalizer out of memory\n");
                return TV_RUN_ERROR;
            }
            if (arr->data && !was_embedded)
                tv_array_data_release(core->gc, arr);
            if (arr->nullbm && !was_embedded)
                TV_FREE(arr->nullbm);
            arr->data = new_data;
            arr->cap = new_cap;
            if (new_nullbm) arr->nullbm = new_nullbm;
        }
        memcpy(arr->data + len * esize, &R[b], esize);
        arr->len = len + 1;
        if (arr->isptr) {
            tv_gc_write_barrier_ptr(core->gc, arr, (void*)R[b].ptr);
        }
        if (arr->nullbm) {
            tv_regfile* rf = core->active_regfile;
            uint32_t base_i = (uint32_t)(core->base - rf->regs);
            if (rf->null_bits && TV_NB_GET(rf, base_i + b)) {
                TV_ARR_NB_SET(arr, len);
            } else {
                TV_ARR_NB_CLR(arr, len);
            }
        }
        break;
    }

    case ARRAY_GET_NB_R: {
        tv_array* arr = (tv_array*)R[b].ptr;
        if (TV_UNLIKELY(!arr)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint64_t idx = R[c].u64;
        if (TV_UNLIKELY(idx >= arr->len)) {
            tv_set_index_oob_error(core, pc, idx, arr->len); return TV_RUN_ERROR;
        }
        R[a].u64 = 0;
        switch (arr->esize) {
        case 8: R[a].u64 = ((uint64_t*)arr->data)[idx]; break;
        case 4: R[a].u32 = ((uint32_t*)arr->data)[idx]; break;
        case 2: R[a].u16 = ((uint16_t*)arr->data)[idx]; break;
        case 1: R[a].u8  = ((uint8_t*) arr->data)[idx]; break;
        }
        tv_regfile* rf = core->active_regfile;
        if (rf->null_bits && arr->nullbm) {
            uint32_t base_i = (uint32_t)(core->base - rf->regs);
            uint32_t abs_a = base_i + a;
            if (TV_ARR_NB_GET(arr, idx)) TV_NB_SET(rf, abs_a);
            else TV_NB_CLR(rf, abs_a);
        }
        break;
    }

    case ARRAY_SET_NB_RR: {
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint64_t idx = R[b].u64;
        if (TV_UNLIKELY(idx >= arr->len)) {
            tv_set_index_oob_error(core, pc, idx, arr->len); return TV_RUN_ERROR;
        }
        switch (arr->esize) {
        case 8: ((uint64_t*)arr->data)[idx] = R[c].u64; break;
        case 4: ((uint32_t*)arr->data)[idx] = R[c].u32; break;
        case 2: ((uint16_t*)arr->data)[idx] = R[c].u16; break;
        case 1: ((uint8_t*) arr->data)[idx] = R[c].u8;  break;
        }
        if (arr->nullbm) {
            tv_regfile* rf = core->active_regfile;
            uint32_t base_i = (uint32_t)(core->base - rf->regs);
            if (rf->null_bits && TV_NB_GET(rf, base_i + c))
                TV_ARR_NB_SET(arr, idx);
            else
                TV_ARR_NB_CLR(arr, idx);
        }
        break;
    }

    case ARRAY_SET_NB_NN_RR: {
        tv_array* arr = (tv_array*)R[a].ptr;
        if (TV_UNLIKELY(!arr)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        uint64_t idx = R[b].u64;
        if (TV_UNLIKELY(idx >= arr->len)) {
            tv_set_index_oob_error(core, pc, idx, arr->len); return TV_RUN_ERROR;
        }
        switch (arr->esize) {
        case 8: ((uint64_t*)arr->data)[idx] = R[c].u64; break;
        case 4: ((uint32_t*)arr->data)[idx] = R[c].u32; break;
        case 2: ((uint16_t*)arr->data)[idx] = R[c].u16; break;
        case 1: ((uint8_t*) arr->data)[idx] = R[c].u8;  break;
        }
        if (arr->nullbm) TV_ARR_NB_CLR(arr, idx);
        break;
    }

    case STRUCT_SET_NB_NN_I: {
        tv_struct* s = (tv_struct*)R[b].ptr;
        if (TV_UNLIKELY(!s)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        s->data[c] = R[a].u64;
        uint8_t* nullbm = tv_struct_nullbm(s);
        nullbm[c / 8] &= ~(1 << (c % 8));
        break;
    }

    case CLASS_SET_NB_NN_I: {
        tv_class* cls = (tv_class*)R[b].ptr;
        if (TV_UNLIKELY(!cls)) { tv_set_null_deref_error(core, pc); return TV_RUN_ERROR; }
        if (c >= cls->nfields) return -1;
        memcpy(cls->data + cls->foffset[c], &R[a].u64, 8);
        uint8_t* nullbm = tv_class_nullbm(cls);
        nullbm[c / 8] &= ~(1 << (c % 8));
        break;
    }


    case PROC_SPAWN: {
        tv_process* child = (tv_process*)tv_op_proc_spawn(core, core->const_base[-(int32_t)d]);
        if (TV_UNLIKELY(!child)) {                /* a bad index or a full table: the C handler reports it */
            core->resume_pc = pc - 1;
            core->single_step = 1;
            int rc = tv_core_run(core);
            if (rc == TV_SINGLE_STEP) return 0;
            if (rc == TV_RUN_OK) return 3;
            return rc;
        }
        R[a].ptr = (uintptr_t)child;
        /* The compiler emits contiguous argument words and a start. Keep
         * ordinary arguments in this dispatch. Leave pointer sharing,
         * nullable values and guarded awaits to their own handlers. */
#ifdef TV_ASM_COUNTERS
        if (!asm_diag_enabled)
#endif
        {
            while (bc_a(*pc) == a) {
                uint32_t arg = *pc;
                if (bc_op(arg) == PROC_SET_ARG_CHAN)
                    tv_op_proc_set_arg_chan(core, child, bc_c(arg), (tv_channel*)R[bc_b(arg)].ptr);
                else if (bc_op(arg) == PROC_SET_ARG)
                    tv_op_proc_set_arg(child, bc_c(arg), R[bc_b(arg)]);
                else break;
                ++pc;
            }
            if (bc_op(*pc) == PROC_START && bc_a(*pc) == a) {
                core->resume_pc = pc;
                d = bc_d(*pc);
                ++pc;
                op = PROC_START;
                goto start_child;
            }
        }
        break;
    }

    case PROC_SET_ARG_CHAN:
        tv_op_proc_set_arg_chan(core, (tv_process*)R[a].ptr, c, (tv_channel*)R[b].ptr);
        break;

    case PROC_SET_ARG_PTR: {
        tv_process* child = (tv_process*)R[a].ptr;
        TV_SAN_CHECK(tv_san_share(core, child, (void*)R[b].ptr, pc));
        if (__builtin_expect(tv_guard_on, 1)) tv_guard_note_arg(core, child, (void*)R[b].ptr);
        tv_op_proc_set_arg_ptr(core, child, c, (void*)R[b].ptr);
        break;
    }

    case PROC_AWAIT: case PROC_TRY_AWAIT: {
        core->resume_pc = pc - 1;
        core->single_step = 1;
        int rc = tv_core_run(core);
        if (rc == TV_SINGLE_STEP) return 0;
        if (rc == TV_RUN_OK) return 3;
        return rc;
    }

    case PROC_START: case PROC_RUN_AWAIT:
    start_child: {
        tv_process* child = (tv_process*)R[a].ptr;
        if (TV_UNLIKELY(!tv_guard_on) || (child && !child->guard_nroots)) {
            if (tv_guard_on && (op == PROC_START ? (d & 4) != 0 : ((pc[0] & 0xFF) == PROC_GET_RET_PTR && bc_c(pc[0])))) child->guard_plain = 1;
            if (op == PROC_RUN_AWAIT && tv_guard_on) child->guard_inplace_of = (tv_process*)core->owner_process;
            if (op == PROC_START) {
                core->gc_saved_pc = pc - 1;
                void* wrapper = tv_op_proc_start(core, child, (uint8_t)((d & 1) != 0));
                if (TV_UNLIKELY(!wrapper && (d & 1) == 0)) {
                    fprintf(stderr, "typev: PROC_START out of memory for the handle\n");
                    return TV_RUN_ERROR;
                }
                core->base[a].ptr = (uintptr_t)wrapper;
                break;
            }
            core->resume_pc = pc - 1;
            core->single_step = 1;
            int rc = tv_core_run(core);
            if (rc == TV_SINGLE_STEP) return 0;
            if (rc == TV_RUN_OK) return 3;
            return rc;
        }
    }
    /* fallthrough */
    case PROC_SPAWN_CL: case PROC_GET_RET_PTR: {
        guard_step g;
        if (__builtin_expect(tv_guard_on, 1)) guard_before(core, pc - 1, &g);
        core->resume_pc = pc - 1;
        core->single_step = 1;
        int rc = tv_core_run(core);
        if (rc == TV_SINGLE_STEP) rc = 0;
        else if (rc == TV_RUN_OK) rc = 3;
        if (__builtin_expect(tv_guard_on, 1) && (rc == 0 || rc == 3)) guard_after(core, &g, 1);
        return rc;
    }

    case FS_RET_N:
    case PROC_SET_ARG_NB:
    case PROC_GET_RET_NB:
    case CORO_SET_ARG_NB:
    case CORO_GET_RET_NB: {
        core->resume_pc = pc - 1;
        core->single_step = 1;
        int rc = tv_core_run(core);
        if (rc == TV_SINGLE_STEP) return 0;
        if (rc == TV_RUN_OK) return 3;
        return rc;
    }


    default: {
#ifdef TV_ASM_COUNTERS
        if (asm_diag_enabled) {
            atomic_fetch_add(&fallback_default_count, 1);
            fprintf(stderr, "[ASM_DIAG] default fallback: op=%u pc=%p\n",
                    op, (void*)(pc-1));
        }
#endif
        core->resume_pc = pc - 1;
        core->single_step = 1;
        int rc = tv_core_run(core);
        if (rc == TV_SINGLE_STEP) return 0;
        if (rc == TV_RUN_OK) return 3;
        return rc;
    }
    }

    core->resume_pc = pc;
    return 0;
}



#if TV_ENABLE_JIT
#define DISPATCH_SIZE   256
#define HELPER_SLOTS    14
#define TABLE_SIZE      (DISPATCH_SIZE + HELPER_SLOTS)

static void* asm_dispatch_table[TABLE_SIZE];


#define G(op) globals[GLOB_BC_##op]

void** tv_asm_dispatch_init(void) {
    void** globals = tv_dynasm_build();
    if (!globals) {
        fprintf(stderr, "typev: DynASM build failed\n");
        return NULL;
    }

    vm_entry_fn = (tv_vm_entry_fn)globals[GLOB_vm_entry];

    tv_null_trap_install(globals[GLOB_vm_exit_null_deref]);

    void* fallback = globals[GLOB_vm_fallback];
    for (int i = 0; i < DISPATCH_SIZE; i++) {
        asm_dispatch_table[i] = fallback;
    }

    asm_dispatch_table[MOV_RR]       = G(MOV_RR);
    asm_dispatch_table[MOV_RI]       = G(MOV_RI);
    asm_dispatch_table[MOV_RK_32]    = G(MOV_RK_32);
    asm_dispatch_table[MOV_RK_64]    = G(MOV_RK_64);
    asm_dispatch_table[MOV_RG]       = G(MOV_RG);
    asm_dispatch_table[MOV_GR]       = G(MOV_GR);
    asm_dispatch_table[MOV_ZERO]     = globals[GLOB_BC_MOV_NULL];


    asm_dispatch_table[LT_I]   = G(LT_I);
    asm_dispatch_table[LT_U]   = G(LT_U);
    asm_dispatch_table[LT_F]   = G(LT_F);
    asm_dispatch_table[LT_D]   = G(LT_D);
    asm_dispatch_table[GE_I]   = G(GE_I);
    asm_dispatch_table[GE_U]   = G(GE_U);
    asm_dispatch_table[GE_F]   = G(GE_F);
    asm_dispatch_table[GE_D]   = G(GE_D);
    asm_dispatch_table[LE_I]   = G(LE_I);
    asm_dispatch_table[LE_U]   = G(LE_U);
    asm_dispatch_table[LE_F]   = G(LE_F);
    asm_dispatch_table[LE_D]   = G(LE_D);
    asm_dispatch_table[GT_I]   = G(GT_I);
    asm_dispatch_table[GT_U]   = G(GT_U);
    asm_dispatch_table[GT_F]   = G(GT_F);
    asm_dispatch_table[GT_D]   = G(GT_D);
    asm_dispatch_table[EQ_IU]  = G(EQ_IU);
    asm_dispatch_table[EQ_F]   = G(EQ_F);
    asm_dispatch_table[EQ_D]   = G(EQ_D);
    asm_dispatch_table[NE_IU]  = G(NE_IU);
    asm_dispatch_table[NE_F]   = G(NE_F);
    asm_dispatch_table[NE_D]   = G(NE_D);
    asm_dispatch_table[EQ_S]   = G(EQ_S);
    asm_dispatch_table[NE_S]   = G(NE_S);
    asm_dispatch_table[ISTRUE] = G(ISTRUE);
    asm_dispatch_table[ISFALSE]= G(ISFALSE);
    asm_dispatch_table[ISTC]   = G(ISTC);
    asm_dispatch_table[ISFC]   = G(ISFC);

    asm_dispatch_table[LT_I_RI]  = G(LT_I_RI);
    asm_dispatch_table[LT_U_RI]  = G(LT_U_RI);
    asm_dispatch_table[GE_I_RI]  = G(GE_I_RI);
    asm_dispatch_table[GE_U_RI]  = G(GE_U_RI);
    asm_dispatch_table[LE_I_RI]  = G(LE_I_RI);
    asm_dispatch_table[LE_U_RI]  = G(LE_U_RI);
    asm_dispatch_table[GT_I_RI]  = G(GT_I_RI);
    asm_dispatch_table[GT_U_RI]  = G(GT_U_RI);
    asm_dispatch_table[EQ_IU_RI] = G(EQ_IU_RI);
    asm_dispatch_table[NE_IU_RI] = G(NE_IU_RI);

    asm_dispatch_table[NOT]    = G(NOT);
    asm_dispatch_table[NEG_I]  = G(NEG_I);
    asm_dispatch_table[NEG_F]  = G(NEG_F);
    asm_dispatch_table[NEG_D]  = G(NEG_D);

    asm_dispatch_table[ADD_IU_RR] = G(ADD_IU_RR);
    asm_dispatch_table[ADD_IU_RI] = G(ADD_IU_RI);
    asm_dispatch_table[ADD_F_RR]  = G(ADD_F_RR);
    asm_dispatch_table[ADD_F_RI]  = G(ADD_F_RI);
    asm_dispatch_table[ADD_D_RR]  = G(ADD_D_RR);
    asm_dispatch_table[ADD_D_RI]  = G(ADD_D_RI);
    asm_dispatch_table[SUB_IU_RR] = G(SUB_IU_RR);
    asm_dispatch_table[SUB_IU_RI] = G(SUB_IU_RI);
    asm_dispatch_table[SUB_F_RR]  = G(SUB_F_RR);
    asm_dispatch_table[SUB_F_RI]  = G(SUB_F_RI);
    asm_dispatch_table[SUB_D_RR]  = G(SUB_D_RR);
    asm_dispatch_table[SUB_D_RI]  = G(SUB_D_RI);
    asm_dispatch_table[MUL_IU_RR] = G(MUL_IU_RR);
    asm_dispatch_table[MUL_IU_RI] = G(MUL_IU_RI);
    asm_dispatch_table[MUL_F_RR]  = G(MUL_F_RR);
    asm_dispatch_table[MUL_F_RI]  = G(MUL_F_RI);
    asm_dispatch_table[MUL_D_RR]  = G(MUL_D_RR);
    asm_dispatch_table[MUL_D_RI]  = G(MUL_D_RI);
    asm_dispatch_table[DIV_I_RR]  = G(DIV_I_RR);
    asm_dispatch_table[DIV_I_RI]  = G(DIV_I_RI);
    asm_dispatch_table[DIV_U_RR]  = G(DIV_U_RR);
    asm_dispatch_table[DIV_U_RI]  = G(DIV_U_RI);
    asm_dispatch_table[DIV_F_RR]  = G(DIV_F_RR);
    asm_dispatch_table[DIV_F_RI]  = G(DIV_F_RI);
    asm_dispatch_table[DIV_D_RR]  = G(DIV_D_RR);
    asm_dispatch_table[DIV_D_RI]  = G(DIV_D_RI);
    asm_dispatch_table[MOD_I_RR]  = G(MOD_I_RR);
    asm_dispatch_table[MOD_I_RI]  = G(MOD_I_RI);
    asm_dispatch_table[MOD_U_RR]  = G(MOD_U_RR);
    asm_dispatch_table[MOD_U_RI]  = G(MOD_U_RI);
    asm_dispatch_table[MOD_F_RR]  = G(MOD_F_RR);
    asm_dispatch_table[MOD_F_RI]  = G(MOD_F_RI);
    asm_dispatch_table[MOD_D_RR]  = G(MOD_D_RR);
    asm_dispatch_table[MOD_D_RI]  = G(MOD_D_RI);

    asm_dispatch_table[SHL_RR]    = G(SHL_RR);
    asm_dispatch_table[SHL_RI]    = G(SHL_RI);
    asm_dispatch_table[SHR_I_RR]  = G(SHR_I_RR);
    asm_dispatch_table[SHR_I_RI]  = G(SHR_I_RI);
    asm_dispatch_table[SHR_U_RR]  = G(SHR_U_RR);
    asm_dispatch_table[SHR_U_RI]  = G(SHR_U_RI);

    asm_dispatch_table[AND_RR]    = G(AND_RR);
    asm_dispatch_table[OR_RR]     = G(OR_RR);

    asm_dispatch_table[BAND_RR]   = G(BAND_RR);
    asm_dispatch_table[BAND_RI]   = G(BAND_RI);
    asm_dispatch_table[BAND_RK]   = G(BAND_RK);
    asm_dispatch_table[BOR_RR]    = G(BOR_RR);
    asm_dispatch_table[BOR_RI]    = G(BOR_RI);
    asm_dispatch_table[BOR_RK]    = G(BOR_RK);
    asm_dispatch_table[BXOR_RR]   = G(BXOR_RR);
    asm_dispatch_table[BXOR_RI]   = G(BXOR_RI);
    asm_dispatch_table[BXOR_RK]   = G(BXOR_RK);
    asm_dispatch_table[BNOT]      = G(BNOT);

    asm_dispatch_table[CAST]      = G(CAST);

    asm_dispatch_table[FORII]     = G(FORII);
    asm_dispatch_table[FORIU]     = G(FORIU);
    asm_dispatch_table[FORLI]     = G(FORLI);
    asm_dispatch_table[FORLU]     = G(FORLU);
    asm_dispatch_table[JMP]       = G(JMP);

    asm_dispatch_table[STRUCT_ALLOC_I]  = G(STRUCT_ALLOC_I);
    asm_dispatch_table[STRUCT_ALLOC_R]  = G(STRUCT_ALLOC_R);
    asm_dispatch_table[STRUCT_GET_R]    = G(STRUCT_GET_R);
    asm_dispatch_table[STRUCT_GET_I]    = G(STRUCT_GET_I);
    asm_dispatch_table[STRUCT_SET_R]    = G(STRUCT_SET_R);
    asm_dispatch_table[STRUCT_SET_I]    = G(STRUCT_SET_I);

    asm_dispatch_table[CLASS_ALLOC]         = G(CLASS_ALLOC);
    asm_dispatch_table[CLASS_GET_R]         = G(CLASS_GET_R);
    asm_dispatch_table[CLASS_GET_I]         = G(CLASS_GET_I);
    asm_dispatch_table[CLASS_SET_R]         = G(CLASS_SET_R);
    asm_dispatch_table[CLASS_SET_I]         = G(CLASS_SET_I);
    asm_dispatch_table[OP_INTERFACE_IS_C_I] = G(OP_INTERFACE_IS_C_I);
    asm_dispatch_table[OP_I_HAS_M_I]       = G(OP_I_HAS_M_I);
    asm_dispatch_table[CLASS_GET_METHOD_R]  = G(CLASS_GET_METHOD_R);
    asm_dispatch_table[CLASS_GET_METHOD_I]  = G(CLASS_GET_METHOD_I);

    asm_dispatch_table[ARRAY_ALLOC]       = G(ARRAY_ALLOC);
    asm_dispatch_table[ARRAY_LENGTH]      = G(ARRAY_LENGTH);
    asm_dispatch_table[ARRAY_EXTEND_R]    = G(ARRAY_EXTEND_R);
    asm_dispatch_table[ARRAY_EXTEND_I]    = G(ARRAY_EXTEND_I);
    asm_dispatch_table[ARRAY_SLICE]       = G(ARRAY_SLICE);
    asm_dispatch_table[ARRAY_EXTEND_FROM] = G(ARRAY_EXTEND_FROM);
    asm_dispatch_table[ARRAY_GET_N_R]     = G(ARRAY_GET_N_R);
    asm_dispatch_table[ARRAY_GET_N_I]     = G(ARRAY_GET_N_I);
    asm_dispatch_table[ARRAY_PUSH]        = G(ARRAY_PUSH);
    asm_dispatch_table[ARRAY_SET_N_RR]    = G(ARRAY_SET_N_RR);
    asm_dispatch_table[ARRAY_SET_N_RI]    = G(ARRAY_SET_N_RI);
    asm_dispatch_table[ARRAY_SET_RK]      = G(ARRAY_SET_RK);
    asm_dispatch_table[ARRAY_SET_IR]      = G(ARRAY_SET_IR);
    asm_dispatch_table[ARRAY_SET_II]      = G(ARRAY_SET_II);
    asm_dispatch_table[ARRAY_SET_IK]      = G(ARRAY_SET_IK);

    asm_dispatch_table[ARRAY_SET_PTR_RR]    = G(ARRAY_SET_PTR_RR);
    asm_dispatch_table[ARRAY_SET_PTR_RI]    = G(ARRAY_SET_PTR_RI);
    asm_dispatch_table[STRUCT_SET_PTR_RR]   = G(STRUCT_SET_PTR_RR);
    asm_dispatch_table[STRUCT_SET_PTR_RI]   = G(STRUCT_SET_PTR_RI);

    asm_dispatch_table[CLOSURE_ALLOC]      = G(CLOSURE_ALLOC);
    asm_dispatch_table[CLOSURE_PUSH_ENV]   = G(CLOSURE_PUSH_ENV);
    asm_dispatch_table[CLOSURE_PUSH_ENV_PTR] = G(CLOSURE_PUSH_ENV_PTR);
    asm_dispatch_table[CLOSURE_CALL]       = G(CLOSURE_CALL);

    asm_dispatch_table[CORO_ALLOC]         = G(CORO_ALLOC);
    asm_dispatch_table[CORO_ALLOC_FROM]    = G(CORO_ALLOC_FROM);
    asm_dispatch_table[CORO_STATE]         = G(CORO_STATE);
    asm_dispatch_table[CORO_CALL]          = G(CORO_CALL);
    asm_dispatch_table[CORO_YIELD]         = G(CORO_YIELD);
    asm_dispatch_table[CORO_RETURN]        = G(CORO_RETURN);
    asm_dispatch_table[CORO_RESET]         = G(CORO_RESET);
    asm_dispatch_table[CORO_FINISH]        = G(CORO_FINISH);
    asm_dispatch_table[CORO_FN_ALLOC]      = G(CORO_FN_ALLOC);
    asm_dispatch_table[CORO_GET_RET_R]     = G(CORO_GET_RET_R);

    asm_dispatch_table[CORO_SET_ARG]       = G(CORO_SET_ARG);

    asm_dispatch_table[STR_EALLOC]  = G(STR_EALLOC);
    asm_dispatch_table[STR_ALLOC]   = G(STR_ALLOC);
    asm_dispatch_table[STR_BALLOC]  = G(STR_BALLOC);
    asm_dispatch_table[STR_OP]      = G(STR_OP);
    asm_dispatch_table[STR_CAT_S_R] = G(STR_CAT_S_R);
    asm_dispatch_table[STR_CAT_S_K] = G(STR_CAT_S_K);
    asm_dispatch_table[STR_CAT_I_R] = G(STR_CAT_I_R);
    asm_dispatch_table[STR_CAT_I_K] = G(STR_CAT_I_K);
    asm_dispatch_table[STR_CAT_U_R] = G(STR_CAT_U_R);
    asm_dispatch_table[STR_CAT_U_K] = G(STR_CAT_U_K);
    asm_dispatch_table[STR_CAT_F_R] = G(STR_CAT_F_R);
    asm_dispatch_table[STR_CAT_F_K] = G(STR_CAT_F_K);
    asm_dispatch_table[STR_CAT_D_R] = G(STR_CAT_D_R);
    asm_dispatch_table[STR_CAT_D_K] = G(STR_CAT_D_K);
    asm_dispatch_table[STR_CAT_PTR_R] = G(STR_CAT_PTR_R);

    asm_dispatch_table[EXIT]      = G(EXIT);

    asm_dispatch_table[CHAN_NEW]       = G(CHAN_NEW);
    asm_dispatch_table[CHAN_SEND]      = G(CHAN_SEND);
    asm_dispatch_table[CHAN_RECV]      = G(CHAN_RECV);
    asm_dispatch_table[CHAN_CLOSE]     = G(CHAN_CLOSE);
    asm_dispatch_table[CHAN_TRY_RECV]  = G(CHAN_TRY_RECV);
    asm_dispatch_table[CHAN_TRY_SEND]  = G(CHAN_TRY_SEND);
    asm_dispatch_table[CHAN_CH_PREFIX] = G(CHAN_CH_PREFIX);

    asm_dispatch_table[FFI_CLOSE]  = G(FFI_CLOSE);
    asm_dispatch_table[FFI_CALL_D] = G(FFI_CALL_D);

    asm_dispatch_table[THROW]     = G(THROW);

    asm_dispatch_table[PROC_SPAWN]       = G(PROC_SPAWN);
    asm_dispatch_table[PROC_SPAWN_CL]    = G(PROC_SPAWN_CL);
    asm_dispatch_table[PROC_SET_ARG]     = G(PROC_SET_ARG);
    asm_dispatch_table[PROC_SET_ARG_CHAN] = G(PROC_SET_ARG_CHAN);
    asm_dispatch_table[PROC_START]       = G(PROC_START);
    asm_dispatch_table[PROC_AWAIT]       = G(PROC_AWAIT);
    asm_dispatch_table[PROC_YIELD]       = G(PROC_YIELD);
    asm_dispatch_table[PROC_SELF]        = G(PROC_SELF);
    asm_dispatch_table[PROC_PID]         = G(PROC_PID);
    asm_dispatch_table[PROC_KILL]        = G(PROC_KILL);
    asm_dispatch_table[PROC_GET_RET]     = G(PROC_GET_RET);
    asm_dispatch_table[PROC_GET_ERR]     = G(PROC_GET_ERR);
    asm_dispatch_table[PROC_RUN_AWAIT]   = G(PROC_RUN_AWAIT);

    asm_dispatch_table[SELECT_BEGIN]    = G(SELECT_BEGIN);
    asm_dispatch_table[SELECT_ADD_SEND] = G(SELECT_ADD_SEND);
    asm_dispatch_table[SELECT_ADD_RECV] = G(SELECT_ADD_RECV);
    asm_dispatch_table[SELECT_WAIT]     = G(SELECT_WAIT);

    asm_dispatch_table[REACTOR_WAIT]    = G(REACTOR_WAIT);

    asm_dispatch_table[FS_CALL]         = G(FS_CALL);
    asm_dispatch_table[FS_CALL_R]       = G(FS_CALL_R);
    asm_dispatch_table[FS_CALL_CL]      = G(FS_CALL_CL);
    asm_dispatch_table[FS_RET]          = G(FS_RET);

    asm_dispatch_table[MOV_NULL]        = globals[GLOB_BC_BNT_MOV_NULL];
    asm_dispatch_table[CLR_NULL]        = G(CLR_NULL);
    asm_dispatch_table[MOV_RR_N]       = G(MOV_RR_N);
    asm_dispatch_table[IS_NULL]        = G(IS_NULL);
    asm_dispatch_table[IS_NOT_NULL]    = G(IS_NOT_NULL);
    asm_dispatch_table[UOBJ_EQ]        = G(UOBJ_EQ);
    asm_dispatch_table[STRUCT_GET_NB_I] = G(STRUCT_GET_NB_I);
    asm_dispatch_table[STRUCT_SET_NB_I] = G(STRUCT_SET_NB_I);
    asm_dispatch_table[CLASS_GET_NB_I]  = G(CLASS_GET_NB_I);
    asm_dispatch_table[CLASS_SET_NB_I]  = G(CLASS_SET_NB_I);
    asm_dispatch_table[ARRAY_GET_NB_R]     = G(ARRAY_GET_NB_R);
    asm_dispatch_table[ARRAY_SET_NB_RR]    = G(ARRAY_SET_NB_RR);
    asm_dispatch_table[ARRAY_SET_NB_NN_RR] = G(ARRAY_SET_NB_NN_RR);
    asm_dispatch_table[STRUCT_SET_NB_NN_I] = G(STRUCT_SET_NB_NN_I);
    asm_dispatch_table[CLASS_SET_NB_NN_I]  = G(CLASS_SET_NB_NN_I);

    asm_dispatch_table[PREFIX_F]        = G(PREFIX_F);
    asm_dispatch_table[TAILREC]         = G(TAILREC);

    asm_dispatch_table[DISPATCH_SIZE + 1] = (void*)tv_safepoint_slow;
    asm_dispatch_table[DISPATCH_SIZE + 2] = (void*)asm_fallback_exec;
    asm_dispatch_table[DISPATCH_SIZE + 4] = (void*)tv_regfile_grow;
    asm_dispatch_table[DISPATCH_SIZE + 5] = (void*)tv_asm_fs_ret;
    asm_dispatch_table[DISPATCH_SIZE + 6] = (void*)tv_gc_write_barrier_ptr_fn;
    asm_dispatch_table[DISPATCH_SIZE + 7] = (void*)tv_guard_push_asm;
    asm_dispatch_table[DISPATCH_SIZE + 8] = (void*)fmodf;
    asm_dispatch_table[DISPATCH_SIZE + 9] = (void*)fmod;
    asm_dispatch_table[DISPATCH_SIZE + 10] = (void*)tv_op_class_alloc;
#if defined(__aarch64__) || defined(_M_ARM64)
    asm_dispatch_table[ARENA_BEGIN] = G(ARENA_BOUNDARY);
    asm_dispatch_table[ARENA_END] = G(ARENA_BOUNDARY);
    asm_dispatch_table[DISPATCH_SIZE + 3] = (void*)tv_message_boundary;
    asm_dispatch_table[DISPATCH_SIZE + 11] = (void*)tv_op_struct_alloc;
    asm_dispatch_table[DISPATCH_SIZE + 12] = (void*)tv_op_chan_send;
    asm_dispatch_table[DISPATCH_SIZE + 13] = (void*)tv_op_chan_recv;
#endif


    if (tv_env_has("TV_DUMP_HANDLERS")) {
        fprintf(stderr, "=== DynASM handler addresses ===\n");
        fprintf(stderr, "vm_entry:    %p\n", (void*)vm_entry_fn);
        fprintf(stderr, "fallback:    %p\n", fallback);
        fprintf(stderr, "MOV_RR:      %p\n", asm_dispatch_table[MOV_RR]);
        fprintf(stderr, "MOV_RI:      %p\n", asm_dispatch_table[MOV_RI]);
        fprintf(stderr, "MOV_RK_32:   %p\n", asm_dispatch_table[MOV_RK_32]);
        fprintf(stderr, "LE_U:        %p\n", asm_dispatch_table[LE_U]);
        fprintf(stderr, "JMP:         %p\n", asm_dispatch_table[JMP]);
        fprintf(stderr, "ADD_IU_RR:   %p\n", asm_dispatch_table[ADD_IU_RR]);
        fprintf(stderr, "SUB_IU_RR:   %p\n", asm_dispatch_table[SUB_IU_RR]);
        fprintf(stderr, "FS_CALL:     %p\n", asm_dispatch_table[FS_CALL]);
        fprintf(stderr, "FS_RET:      %p\n", asm_dispatch_table[FS_RET]);
        fprintf(stderr, "================================\n");
    }

    {
        char* fo = tv_env_get("TV_ASM_FALLBACK_OPS");
        if (fo && fo[0]) {
            const char* q = fo; int n = 0;
            while (*q) {
                char* end; long v = strtol(q, &end, 10);
                if (end == q) { q++; continue; }
                if (v >= 0 && v < DISPATCH_SIZE) { asm_dispatch_table[v] = fallback; n++; }
                q = end;
            }
            fprintf(stderr, "typev: TV_ASM_FALLBACK_OPS: %d opcode(s) forced to the C fallback\n", n);
        }
        tv_env_free(fo);
    }
    return asm_dispatch_table;
}

#undef G
#endif /* TV_ENABLE_JIT */


#if !TV_ENABLE_JIT
void*  tv_dynasm_code_base = NULL;
size_t tv_dynasm_code_size = 0;
#endif

#if (defined(__APPLE__) && defined(__aarch64__)) || (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__)))
#include <signal.h>
#include <sys/ucontext.h>
#include <pthread.h>

extern void*  tv_dynasm_code_base;
extern size_t tv_dynasm_code_size;

static void*        g_null_deref_stub = NULL;
static int          g_hard_null_env = 0;
static struct sigaction g_prev_segv, g_prev_bus;
static _Thread_local int g_tls_vm_worker = 0;

#define TV_NULL_WINDOW 65544u

static int tv_null_trap_hard_off(void) {
#if defined(__SANITIZE_ADDRESS__)
    return 1;
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
    return 1;
#  endif
#endif
    return g_hard_null_env;
}

static void tv_null_trap_handler(int sig, siginfo_t* si, void* uctx_v) {
    ucontext_t* uc = (ucontext_t*)uctx_v;
#if defined(__APPLE__)
    uintptr_t fault_pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
#elif defined(__aarch64__)
    uintptr_t fault_pc = (uintptr_t)uc->uc_mcontext.pc;
#else
    uintptr_t fault_pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#endif
    uintptr_t addr     = (uintptr_t)si->si_addr;

    int convert = g_tls_vm_worker
        && g_null_deref_stub
        && !tv_null_trap_hard_off()
        && (sig == SIGBUS || si->si_code == SEGV_MAPERR || si->si_code == SEGV_ACCERR)
        && addr < TV_NULL_WINDOW
        && tv_dynasm_code_base
        && fault_pc >= (uintptr_t)tv_dynasm_code_base
        && fault_pc <  (uintptr_t)tv_dynasm_code_base + tv_dynasm_code_size;

    if (convert) {
#if defined(__APPLE__)
        uc->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)g_null_deref_stub;
#elif defined(__aarch64__)
        uc->uc_mcontext.pc = (unsigned long)(uintptr_t)g_null_deref_stub;
#else
        uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)g_null_deref_stub;
#endif
        return;
    }

    struct sigaction* prev = (sig == SIGBUS) ? &g_prev_bus : &g_prev_segv;
    sigaction(sig, prev, NULL);
    if ((prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction &&
        prev->sa_sigaction != tv_null_trap_handler) {
        prev->sa_sigaction(sig, si, uctx_v);
    } else if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN &&
               (void*)prev->sa_handler != (void*)tv_null_trap_handler) {
        prev->sa_handler(sig);
    } else {
        raise(sig);
    }
}

void tv_null_trap_install(void* stub_addr) {
    static int done = 0;
    if (done) return;
    done = 1;
    g_null_deref_stub = stub_addr;
    char* hn = tv_env_get("TV_HARD_NULL");
    g_hard_null_env = hn && hn[0] && strcmp(hn, "0") != 0;
    tv_env_free(hn);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = tv_null_trap_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_prev_segv);
    sigaction(SIGBUS,  &sa, &g_prev_bus);
}

static pthread_key_t g_null_stack_key;
static pthread_once_t g_null_stack_once = PTHREAD_ONCE_INIT;
static int g_null_stack_key_ready;
static _Thread_local int g_tls_null_armed;

typedef struct {
    size_t size;
    _Alignas(max_align_t) unsigned char data[];
} tv_null_stack;

static void tv_null_stack_destroy(void* allocation) {
    tv_null_stack* stack = (tv_null_stack*)allocation;
    stack_t cur;
    if (!stack || sigaltstack(NULL, &cur) != 0) return;
    void* mem = stack->data;
    if (!(cur.ss_flags & SS_DISABLE)) {
        uintptr_t owned = (uintptr_t)stack, active = (uintptr_t)cur.ss_sp;
        size_t allocation_size = sizeof(*stack) + stack->size;
        int overlaps = owned <= active ? active - owned < allocation_size
                                       : owned - active < cur.ss_size;
        if (overlaps) {
            if (cur.ss_sp != mem || cur.ss_size != stack->size ||
                (cur.ss_flags & SS_ONSTACK)) return;
            stack_t disabled = cur;
            disabled.ss_flags = SS_DISABLE;
            if (sigaltstack(&disabled, NULL) != 0) return;
        }
    }
    TV_FREE(stack);
}

static void tv_null_stack_at_exit(void) {
    void* mem = pthread_getspecific(g_null_stack_key);
    if (mem && pthread_setspecific(g_null_stack_key, NULL) == 0)
        tv_null_stack_destroy(mem);
}

static void tv_null_stack_key_init(void) {
    if (pthread_key_create(&g_null_stack_key, tv_null_stack_destroy) != 0) return;
    if (atexit(tv_null_stack_at_exit) != 0) {
        pthread_key_delete(g_null_stack_key);
        return;
    }
    g_null_stack_key_ready = 1;
}

void tv_null_trap_thread_init(void) {
    g_tls_vm_worker = 1;
    if (g_tls_null_armed) return;
    stack_t cur;
    if (sigaltstack(NULL, &cur) != 0) return;
    if (!(cur.ss_flags & SS_DISABLE) && cur.ss_sp != NULL) {
        g_tls_null_armed = 1;
        return;
    }
    if (pthread_once(&g_null_stack_once, tv_null_stack_key_init) != 0 ||
        !g_null_stack_key_ready) return;
    tv_null_stack* stack = (tv_null_stack*)pthread_getspecific(g_null_stack_key);
    if (!stack) {
        size_t sz = (size_t)SIGSTKSZ;
        if (sz < 65536) sz = 65536;
        stack = TV_MALLOC(sizeof(*stack) + sz);
        if (!stack) return;
        stack->size = sz;
        if (pthread_setspecific(g_null_stack_key, stack) != 0) {
            TV_FREE(stack);
            return;
        }
    }
    stack_t ss = { .ss_sp = stack->data, .ss_size = stack->size, .ss_flags = 0 };
    if (sigaltstack(&ss, NULL) != 0) return;
    g_tls_null_armed = 1;
}
#elif defined(_WIN32) && defined(_M_X64) && TV_ENABLE_JIT
/* The same classifier as the signal arm, as a vectored exception handler. */
extern void*  tv_dynasm_code_base;
extern size_t tv_dynasm_code_size;

static void*  g_null_deref_stub = NULL;
static int    g_hard_null_env = 0;
static _Thread_local int g_tls_vm_worker = 0;

#define TV_NULL_WINDOW 65544u

static LONG CALLBACK tv_null_trap_veh(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    uintptr_t fault_pc = (uintptr_t)ep->ContextRecord->Rip;
    int convert = er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION
        && er->NumberParameters >= 2
        && g_tls_vm_worker
        && g_null_deref_stub
        && !g_hard_null_env
        && er->ExceptionInformation[1] < TV_NULL_WINDOW
        && tv_dynasm_code_base
        && fault_pc >= (uintptr_t)tv_dynasm_code_base
        && fault_pc <  (uintptr_t)tv_dynasm_code_base + tv_dynasm_code_size;
    if (!convert) return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Rip = (DWORD64)(uintptr_t)g_null_deref_stub;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void tv_null_trap_install(void* stub_addr) {
    static int done = 0;
    if (done) return;
    done = 1;
    g_null_deref_stub = stub_addr;
    char* hn = tv_env_get("TV_HARD_NULL");
    g_hard_null_env = hn && hn[0] && strcmp(hn, "0") != 0;
    tv_env_free(hn);
    AddVectoredExceptionHandler(1, tv_null_trap_veh);
}

void tv_null_trap_thread_init(void) {
    g_tls_vm_worker = 1;
}
#else
void tv_null_trap_install(void* stub_addr) { (void)stub_addr; }
void tv_null_trap_thread_init(void) {}
#endif

#if TV_ENABLE_JIT
int tv_core_run_asm(tv_core* core) {
    if (!core || !core->program) return -1;

    tv_loaded_program* prog = core->program;
    if (prog->entry_func_index >= prog->num_functions) {
        fprintf(stderr, "typev: invalid entry function index %u\n",
                prog->entry_func_index);
        return -1;
    }

    if (core->gc) {
        core->gc->core = core;
    }

    uint32_t* pc;
    if (core->resume_pc) {
        pc = core->resume_pc;
        core->resume_pc = NULL;
    } else {
        pc = (uint32_t*)core->code;
    }

    if (core->select_resume_ctx) {
        core->single_step = 0;
        core->resume_pc = pc;
        if (!TV_UNLIKELY(tv_guard_on)) return tv_core_run(core);
        core->single_step = 1;                    /* the guard: the C interpreter ends the select, then this engine goes on */
        int src = tv_core_run(core);
        if (src != TV_SINGLE_STEP) return src;    /* the process may be another worker's: the core is not touched */
        pc = core->resume_pc;
        core->resume_pc = NULL;
    }

    if (core->owner_process) {
        tv_process* self = (tv_process*)core->owner_process;
        uint8_t flags = ps_kill_flags(tv_ps_load(&self->packed_state));
        if (flags & TV_KILL_FATAL) {
            if (self->error_code == TV_ERR_NONE)
                if (self->error_code == TV_ERR_NONE) self->error_code = TV_ERR_LINK_CASCADE;
            self->result_is_ptr = 0;
            self->result.u64 = 0;
            return TV_RUN_ERROR;
        }
    }

    static void** dispatch = NULL;
    static _Atomic int asm_init_state = 0;
    int state = atomic_load_explicit(&asm_init_state, memory_order_acquire);
    if (__builtin_expect(state != 2, 0)) {
        if (state == 3) {
            core->single_step = 0;
            core->resume_pc = pc;
            return TV_UNLIKELY(tv_guard_on) ? tv_guard_run_c(core) : tv_core_run(core);
        }
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(&asm_init_state, &expected,
                1, memory_order_acq_rel, memory_order_acquire)) {
            dispatch = tv_asm_dispatch_init();
            if (!dispatch) {
                atomic_store_explicit(&asm_init_state, 3, memory_order_release);
                core->single_step = 0;
                core->resume_pc = pc;
                return TV_UNLIKELY(tv_guard_on) ? tv_guard_run_c(core) : tv_core_run(core);
            }
#ifdef TV_ASM_COUNTERS
            asm_diag_enabled = tv_env_first("TV_ASM_DIAG") == '1';
#endif
            atomic_store_explicit(&asm_init_state, 2, memory_order_release);
        } else {
            while (atomic_load_explicit(&asm_init_state, memory_order_acquire) == 1)
                tv_thread_yield();
            if (atomic_load_explicit(&asm_init_state, memory_order_acquire) == 3) {
                core->single_step = 0;
                core->resume_pc = pc;
                return TV_UNLIKELY(tv_guard_on) ? tv_guard_run_c(core) : tv_core_run(core);
            }
        }
    }

    tv_null_trap_thread_init();
    int rc = vm_entry_fn(core, pc, dispatch);
#ifdef TV_ASM_COUNTERS
    if (asm_diag_enabled) tv_asm_dump_diag();
#endif
    if (rc == TV_RUN_ERROR && core->owner_process) {
        tv_process* p = (tv_process*)core->owner_process;
        if (p->error_code == TV_ERR_NULL_DEREF && !p->error_msg) {
            tv_set_null_deref_error(core, core->gc_saved_pc);
        }
        else if (p->error_code == TV_ERR_INDEX_OOB && !p->error_msg) {
            tv_set_index_oob_error(core, core->gc_saved_pc, (uint64_t)-1, (uint64_t)-1);
        }
    }
    return rc;
}

#else /* !TV_ENABLE_JIT */

/* No backend on this platform. The symbol stays so TV_CORE_RUN still links;
 * tv_should_use_asm() is forced off beside it, so this is not reached in
 * practice and delegating is the honest behaviour if it ever is. */
int tv_core_run_asm(tv_core* core) {
    return tv_core_run(core);
}

#endif /* TV_ENABLE_JIT */
