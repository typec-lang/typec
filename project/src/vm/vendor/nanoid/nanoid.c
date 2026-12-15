#include "nanoid.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// default alphabet list (URL-friendly, 64 symbols)
// updated to nanoid 2.0
static const char default_alphabet[] = {
    '-', '_',
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9',
    'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
    'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
    '\0'
};

// --- fast, NON-cryptographic generators (rand()) -------------------------

char* custom(const char alphs[], int size) {
    if (size <= 0) return NULL;

    int alph_size = (int) strlen(alphs);
    if (alph_size <= 0) return NULL;

    char *id = (char *) malloc((size_t) size + 1);
    if (id == NULL) return NULL;

    // largest multiple of alph_size that fits in [0, RAND_MAX] -> unbiased
    int limit = RAND_MAX - (RAND_MAX % alph_size);

    for (int i = 0; i < size; i++) {
        int random_num;
        do {
            random_num = rand();
        } while (random_num >= limit);

        id[i] = alphs[random_num % alph_size];
    }

    id[size] = '\0';
    return id;
}

char* generate(int size) {
    return custom(default_alphabet, size);
}

char* simple(void) {
    return generate(21);
}

// --- cryptographically secure generators ---------------------------------

// Pick the secure random source at compile time.
// Priority: arc4random_buf (macOS/BSD/glibc >= 2.36) -> BCryptGenRandom
// (Windows) -> /dev/urandom (other POSIX). Define NANOID_USE_URANDOM to force
// the /dev/urandom fallback where it exists.
#if !defined(NANOID_USE_URANDOM) && (                                       \
        defined(__APPLE__)    || defined(__OpenBSD__) ||                    \
        defined(__FreeBSD__)  || defined(__NetBSD__)  ||                    \
        defined(__DragonFly__) ||                                          \
        (defined(__GLIBC__) && (__GLIBC__ > 2 ||                            \
                                (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 36))))
    #define NANOID__SRC_ARC4RANDOM 1
#elif !defined(NANOID_USE_URANDOM) && defined(_WIN32)
    #define NANOID__SRC_WIN_BCRYPT 1
    #include <windows.h>
    #include <bcrypt.h>
    #if defined(_MSC_VER)
        #pragma comment(lib, "bcrypt")
    #endif
#else
    #define NANOID__SRC_URANDOM 1
#endif

// Fill `buf` with `n` cryptographically secure bytes. Returns 0 on success.
static int nanoid__fill_random(unsigned char *buf, size_t n) {
#if defined(NANOID__SRC_ARC4RANDOM)
    arc4random_buf(buf, n);
    return 0;
#elif defined(NANOID__SRC_WIN_BCRYPT)
    NTSTATUS s = BCryptGenRandom(NULL, buf, (ULONG) n,
                                 BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return BCRYPT_SUCCESS(s) ? 0 : -1;
#else
    FILE *src = fopen("/dev/urandom", "rb");
    if (src == NULL) return -1;
    size_t got = fread(buf, 1, n, src);   // single block read, not byte-by-byte
    fclose(src);
    return got == n ? 0 : -1;
#endif
}

char* safe_custom(const char alphs[], int size) {
    if (size <= 0) return NULL;

    size_t alph_size = strlen(alphs);
    // single-byte sampling can only address up to 256 symbols
    if (alph_size == 0 || alph_size > 256) return NULL;

    char *id = (char *) malloc((size_t) size + 1);
    if (id == NULL) return NULL;

    // largest multiple of alph_size that fits in a byte [0, 255] -> unbiased.
    // when alph_size divides 256 (e.g. the default 64) limit == 256, so no
    // byte is ever rejected.
    int limit = 256 - (int) (256 % alph_size);

    unsigned char buf[64];
    size_t avail = 0, pos = 0;
    int i = 0;
    while (i < size) {
        if (pos >= avail) {                       // (re)fill the byte buffer
            if (nanoid__fill_random(buf, sizeof buf) != 0) {
                free(id);
                return NULL;
            }
            avail = sizeof buf;
            pos = 0;
        }
        unsigned char byte = buf[pos++];
        if ((int) byte >= limit) continue;        // reject to remove modulo bias
        id[i++] = alphs[byte % alph_size];
    }

    id[size] = '\0';
    return id;
}

char* safe_generate(int size) {
    return safe_custom(default_alphabet, size);
}

char* safe_simple(void) {
    return safe_generate(21);
}
