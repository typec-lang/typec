#ifndef TV_SOCKET_SPAN_H
#define TV_SOCKET_SPAN_H

#include "typev.h"

static inline uint32_t span_len(uint64_t start, uint64_t want, uint64_t have) {
    if (start >= have) return 0;
    if (want > have - start) want = have - start;
    if (want > INT32_MAX) want = INT32_MAX;
    return (uint32_t)want;
}

typedef struct tv_socket_spans {
    uint8_t* buf;
    uint8_t* buf2;
    uint32_t len;
    uint32_t len2;
} tv_socket_spans;

static inline tv_socket_spans tv_socket_pair_spans(const tv_reg* args, tv_io_op op) {
    const tv_array* a = (const tv_array*)args[1].ptr;
    const tv_array* b = (const tv_array*)args[3].ptr;
    tv_socket_spans pair = {
        a->data, b->data,
        span_len(0, args[2].u64, a->len),
        span_len(0, args[4].u64, b->len)
    };
    if (op == TV_IO_OP_WRITEV && pair.len2 > INT32_MAX - pair.len)
        pair.len2 = INT32_MAX - pair.len;
    return pair;
}

#endif
