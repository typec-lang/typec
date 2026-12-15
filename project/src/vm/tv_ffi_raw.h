
#ifndef TV_FFI_RAW_H
#define TV_FFI_RAW_H

#include "typev.h"

#define TV_FFI_SET_PTR(core, args, idx, val) do {                     \
    (args)[idx].ptr = (uintptr_t)(val);                               \
} while(0)


#endif
