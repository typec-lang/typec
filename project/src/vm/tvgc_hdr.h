#ifndef TVGC_HDR_H
#define TVGC_HDR_H

#include <stdint.h>
#include <stddef.h>

#ifndef TVGC_HAVE_OBJ_HEADER
#define TVGC_HAVE_OBJ_HEADER 1

typedef struct tv_obj_header {
    uint8_t type : 4;
    uint8_t _gc_fast : 1;      /* gray and not shared: a store of a reference needs no barrier call */
    uint8_t _gc_gray : 1;
    uint8_t _shared : 1;       /* another process may read it: its shape is not to change */
    uint8_t _reserved : 1;

    _Atomic uint8_t _gc_immortal;

    uint16_t _vm;
} tv_obj_header;

_Static_assert(sizeof(tv_obj_header) == 4, "object header must stay 4 bytes");

#endif

#define TVGC_GRAY_BIT 0x10u

#define TVGC_TYPE_PROC_HANDLE 10

static inline int tvgc_type_traversable(int type) {
    return (type & 1) || type == TVGC_TYPE_PROC_HANDLE;
}

static inline int tvgc_is_gray(const void* obj) {
    return (*(const uint8_t*)obj & 0x20u) != 0;
}
#define TVGC_REALGRAY_BIT 0x20u
#define TVGC_SHARED_BIT   0x40u
static inline void tvgc_set_gray(void* obj) {
    uint8_t* b = (uint8_t*)obj;
    uint8_t v = *b;
    *b = (uint8_t)(v | TVGC_REALGRAY_BIT | ((v & TVGC_SHARED_BIT) ? 0u : TVGC_GRAY_BIT));
}
static inline void tvgc_clear_gray(void* obj) {
    uint8_t* b = (uint8_t*)obj;
    *b = (uint8_t)(*b & ~(TVGC_REALGRAY_BIT | TVGC_GRAY_BIT));
}

int tvgc_hdr_selftest(void);

#endif
