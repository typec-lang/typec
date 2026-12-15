#ifndef NANOID_H
#define NANOID_H

// A small NanoID implementation in C.
//
// Two families of generators:
//   * custom/generate/simple -- fast, NON-cryptographic (rand()). Predictable;
//     seed with srand() yourself for different output per run. Use only where
//     unguessability does not matter.
//   * safe_custom/safe_generate/safe_simple -- cryptographically secure. Bytes
//     come from arc4random_buf (macOS/BSD/glibc>=2.36) -> BCryptGenRandom
//     (Windows) -> /dev/urandom. Define NANOID_USE_URANDOM to force the
//     /dev/urandom fallback. Return NULL if the random source is unavailable.
//
// All returned buffers are heap-allocated and NUL-terminated; free() them.

// --- fast, NON-cryptographic generators ----------------------------------

// id of `size` symbols from a custom NUL-terminated alphabet (<= 256 symbols)
char* custom(const char alphs[], int size);
// id of `size` symbols from the default alphabet
char* generate(int size);
// id of 21 symbols from the default alphabet
char* simple(void);

// --- cryptographically secure generators ---------------------------------

char* safe_custom(const char alphs[], int size);
char* safe_generate(int size);
char* safe_simple(void);

#endif // NANOID_H
