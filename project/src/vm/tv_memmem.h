#ifndef TV_MEMMEM_H
#define TV_MEMMEM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(_WIN32)
static inline void* tv_memmem(const void* haystack, size_t hlen,
                              const void* needle, size_t nlen) {
    if (nlen == 0) return (void*)haystack;
    if (nlen > hlen) return NULL;
    const uint8_t* s = (const uint8_t*)haystack;
    const uint8_t* n = (const uint8_t*)needle;
    int c = n[0];
    size_t plen = nlen - 1;
    size_t slen = hlen - plen;
    while (slen) {
        const uint8_t* q = (const uint8_t*)memchr(s, c, slen);
        if (!q) break;
        if (plen == 0 || memcmp(q + 1, n + 1, plen) == 0) return (void*)q;
        q++;
        slen -= (size_t)(q - s);
        s = q;
    }
    return NULL;
}
#else
#define tv_memmem memmem
#endif

#endif
