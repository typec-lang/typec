

#include "typev.h"
#include "tvgc.h"
#include "tvobj.h"
#include "tv_utf8.h"
#include <stdlib.h>
#include <stdint.h>
#include <string.h>


tv_string* tv_string_new_copy(tv_core* core, const void* data, size_t len) {
    extern tv_string* tv_str_intern_new(tv_gc* gc, const uint8_t* d, uint64_t len);
    if (len && data)
        return tv_str_intern_new(core->gc, (const uint8_t*)data, (uint64_t)len);
    return tv_str_intern_new(core->gc, (const uint8_t*)"", 0);
}

uintptr_t tv_array_alloc(tv_core* core, uint8_t isptr) {
    int arr_type = TV_OBJ_ARRAY + isptr;
    tv_array* arr = (tv_array*)tv_gc_calloc(core->gc, sizeof(tv_array), arr_type);
    if (arr) {
        arr->isptr = isptr;
        if (TV_UNLIKELY(!tvgc_register_finalizer(core->gc, arr)))
            return 0;
    }
    return (uintptr_t)arr;
}

tv_array* tv_array_new_u8_copy(tv_core* core, const void* data, size_t len) {
    size_t total = sizeof(tv_array) + len;
    tv_array* arr = (tv_array*)tv_gc_alloc(core->gc, total, TV_OBJ_ARRAY);
    if (!arr) return NULL;
    arr->len = (uint64_t)len;
    arr->cap = (uint64_t)len;
    arr->isptr = 0;
    arr->esize = 1;
    arr->ext_flags = 0;
    arr->nullbm = NULL;
    arr->data = (uint8_t*)(arr + 1);
    if (len && data) {
        memcpy(arr->data, data, len);
    }
    return arr;
}

/* After growth, replacement storage follows ordinary array cache policy.
 * At finalization, a transferred buffer is returned directly to malloc. */
void tv_array_packet_release(tv_gc* gc, tv_array* arr) {
    if (gc) {
        size_t bytes = (size_t)arr->cap * arr->esize;
        gc->ext_cells -= (int64_t)((bytes + TVGC_CELL_BYTES - 1) / TVGC_CELL_BYTES);
        if (gc->ext_cells < 0) gc->ext_cells = 0;
    }
    TV_FREE(arr->data);
    arr->ext_flags &= (uint8_t)~TV_ARRAY_EXT_PACKET;
}
