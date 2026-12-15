#ifndef TYPEV_OBJ_H
#define TYPEV_OBJ_H

#include "typev.h"
#include "tvgc.h"

tv_string* tv_string_new_copy(tv_core* core, const void* data, size_t len);
uintptr_t tv_array_alloc(tv_core* core, uint8_t isptr);
void tv_array_packet_release(tv_gc* gc, tv_array* arr);
static inline void tv_array_data_release(tv_gc* gc, tv_array* arr) {
    if (TV_UNLIKELY(arr->ext_flags & TV_ARRAY_EXT_PACKET))
        tv_array_packet_release(gc, arr);
    else tv_arr_data_free(gc, arr->data, (size_t)tv_array_real_cap(arr) * arr->esize);
}
tv_array* tv_array_new_u8_copy(tv_core* core, const void* data, size_t len);

#endif
