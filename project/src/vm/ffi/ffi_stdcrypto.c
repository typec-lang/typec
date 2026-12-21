
#include "tvapi.h"
#include "../tv_ffi_raw.h"

#include "vendor/sha256/sha256.h"
#include "vendor/sha1/sha1.h"
#include "vendor/md5/md5.h"
#include "vendor/monocypher/monocypher.h"

#define XXH_IMPLEMENTATION
#define XXH_STATIC_LINKING_ONLY
#include "vendor/xxhash/xxhash.h"

#include <stdlib.h>
#include <string.h>

#include <stdint.h>


#define SHA512_DIGEST_SIZE 64
#define SHA512_BLOCK_SIZE  128

typedef struct {
    uint64_t state[8];
    uint64_t count[2];
    uint8_t  buf[SHA512_BLOCK_SIZE];
} sha512_ctx;

static const uint64_t K512[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
    0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
    0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
    0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
    0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
    0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
    0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
    0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
    0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
    0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
    0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
    0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull,
};

#define ROTR64(x,n) (((x)>>(n))|((x)<<(64-(n))))
#define CH(x,y,z)  (((x)&(y))^(~(x)&(z)))
#define MAJ(x,y,z) (((x)&(y))^((x)&(z))^((y)&(z)))
#define SIG0(x) (ROTR64(x,28)^ROTR64(x,34)^ROTR64(x,39))
#define SIG1(x) (ROTR64(x,14)^ROTR64(x,18)^ROTR64(x,41))
#define sig0(x) (ROTR64(x,1) ^ROTR64(x,8) ^((x)>>7))
#define sig1(x) (ROTR64(x,19)^ROTR64(x,61)^((x)>>6))

static void sha512_transform(sha512_ctx *ctx, const uint8_t *data) {
    uint64_t W[80], a,b,c,d,e,f,g,h,T1,T2;
    int i;
    for (i = 0; i < 16; i++) {
        W[i]  = ((uint64_t)data[i*8+0]<<56)|((uint64_t)data[i*8+1]<<48)
               |((uint64_t)data[i*8+2]<<40)|((uint64_t)data[i*8+3]<<32)
               |((uint64_t)data[i*8+4]<<24)|((uint64_t)data[i*8+5]<<16)
               |((uint64_t)data[i*8+6]<< 8)|((uint64_t)data[i*8+7]);
    }
    for (; i < 80; i++) W[i] = sig1(W[i-2])+W[i-7]+sig0(W[i-15])+W[i-16];
    a=ctx->state[0]; b=ctx->state[1]; c=ctx->state[2]; d=ctx->state[3];
    e=ctx->state[4]; f=ctx->state[5]; g=ctx->state[6]; h=ctx->state[7];
    for (i = 0; i < 80; i++) {
        T1 = h+SIG1(e)+CH(e,f,g)+K512[i]+W[i];
        T2 = SIG0(a)+MAJ(a,b,c);
        h=g; g=f; f=e; e=d+T1; d=c; c=b; b=a; a=T1+T2;
    }
    ctx->state[0]+=a; ctx->state[1]+=b; ctx->state[2]+=c; ctx->state[3]+=d;
    ctx->state[4]+=e; ctx->state[5]+=f; ctx->state[6]+=g; ctx->state[7]+=h;
}

static void sha512_init(sha512_ctx *ctx) {
    ctx->state[0]=0x6a09e667f3bcc908ull; ctx->state[1]=0xbb67ae8584caa73bull;
    ctx->state[2]=0x3c6ef372fe94f82bull; ctx->state[3]=0xa54ff53a5f1d36f1ull;
    ctx->state[4]=0x510e527fade682d1ull; ctx->state[5]=0x9b05688c2b3e6c1full;
    ctx->state[6]=0x1f83d9abfb41bd6bull; ctx->state[7]=0x5be0cd19137e2179ull;
    ctx->count[0] = ctx->count[1] = 0;
}

static void sha512_update(sha512_ctx *ctx, const uint8_t *data, size_t len) {
    size_t used = (size_t)(ctx->count[0] & 127);
    ctx->count[0] += len;
    if (ctx->count[0] < len) ctx->count[1]++;
    if (used) {
        size_t avail = SHA512_BLOCK_SIZE - used;
        if (len < avail) { memcpy(ctx->buf+used, data, len); return; }
        memcpy(ctx->buf+used, data, avail);
        sha512_transform(ctx, ctx->buf);
        data += avail; len -= avail;
    }
    while (len >= SHA512_BLOCK_SIZE) {
        sha512_transform(ctx, data);
        data += SHA512_BLOCK_SIZE; len -= SHA512_BLOCK_SIZE;
    }
    if (len) memcpy(ctx->buf, data, len);
}

static void sha512_final(sha512_ctx *ctx, uint8_t *hash) {
    size_t used = (size_t)(ctx->count[0] & 127);
    ctx->buf[used++] = 0x80;
    if (used > 112) {
        memset(ctx->buf+used, 0, SHA512_BLOCK_SIZE-used);
        sha512_transform(ctx, ctx->buf);
        used = 0;
    }
    memset(ctx->buf+used, 0, 112-used);
    uint64_t hi = ctx->count[1]<<3 | ctx->count[0]>>61;
    uint64_t lo = ctx->count[0]<<3;
    for (int i = 0; i < 8; i++) ctx->buf[112+i] = (uint8_t)(hi>>(56-i*8));
    for (int i = 0; i < 8; i++) ctx->buf[120+i] = (uint8_t)(lo>>(56-i*8));
    sha512_transform(ctx, ctx->buf);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            hash[i*8+j] = (uint8_t)(ctx->state[i]>>(56-j*8));
}

#if defined(_WIN32)
#  include <windows.h>
#  include <bcrypt.h>
static int csprng_fill(uint8_t *buf, size_t n) {
    while (n) {
        ULONG chunk = n > 0x40000000u ? 0x40000000u : (ULONG)n;
        if (!BCRYPT_SUCCESS(BCryptGenRandom(NULL, buf, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
            return -1;
        buf += chunk;
        n -= chunk;
    }
    return 0;
}
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#  include <stdlib.h>
static int csprng_fill(uint8_t *buf, size_t n) {
    arc4random_buf(buf, n);
    return 0;
}
#else
#  include <sys/random.h>
#  include <errno.h>
static int csprng_fill(uint8_t *buf, size_t n) {
    while (n) {
        ssize_t r = getrandom(buf, n, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        buf += r;
        n -= (size_t)r;
    }
    return 0;
}
#endif

static tv_array *alloc_byte_array(tv_core *core, size_t len) {
    size_t total = sizeof(tv_array) + len;
    tv_array *arr = (tv_array *)tvffi_host->gc_calloc(core, total, TV_OBJ_ARRAY);
    if (!arr) return NULL;
    arr->len     = len;
    arr->cap     = len;
    arr->esize   = 1;
    arr->data    = (uint8_t *)(arr + 1);
    return arr;
}

static const uint8_t *read_byte_array(tv_reg *args, int idx, size_t *out_len) {
    tv_array *arr = (tv_array *)(uintptr_t)args[idx].ptr;
    if (!arr || !arr->data) { *out_len = 0; return NULL; }
    *out_len = (size_t)arr->len;
    return (const uint8_t *)arr->data;
}

static const uint8_t *read_str_bytes(tv_reg *args, int idx, size_t *out_len) {
    tv_string *s = (tv_string *)(uintptr_t)args[idx].ptr;
    if (!s || !s->data) { *out_len = 0; return NULL; }
    *out_len = (size_t)s->len;
    return (const uint8_t *)s->data;
}

#define HMAC_MAX_BLOCK  128
#define HMAC_MAX_DIGEST 64

typedef void (*hash_init_fn)(void *ctx);
typedef void (*hash_update_fn)(void *ctx, const uint8_t *data, size_t len);
typedef void (*hash_final_fn)(void *ctx, uint8_t *hash);

static void hmac_generic(
    const uint8_t *key,  size_t klen,
    const uint8_t *data, size_t dlen,
    uint8_t *out,
    void *ctx,
    hash_init_fn   h_init,
    hash_update_fn h_update,
    hash_final_fn  h_final,
    size_t block_size,
    size_t digest_size)
{
    uint8_t k[HMAC_MAX_BLOCK];
    uint8_t ipad[HMAC_MAX_BLOCK], opad[HMAC_MAX_BLOCK];
    uint8_t inner[HMAC_MAX_DIGEST];

    memset(k, 0, block_size);
    if (klen > block_size) {
        h_init(ctx); h_update(ctx, key, klen); h_final(ctx, k);
    } else {
        if (klen) memcpy(k, key, klen);
    }

    for (size_t i = 0; i < block_size; i++) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5c;
    }

    h_init(ctx);
    h_update(ctx, ipad, block_size);
    h_update(ctx, data, dlen);
    h_final(ctx, inner);

    h_init(ctx);
    h_update(ctx, opad, block_size);
    h_update(ctx, inner, digest_size);
    h_final(ctx, out);
}

static void ffi_crypto_random_bytes(tv_core *core, tv_reg *args) {
    size_t n = (size_t)args[0].u64;
    if (n > SIZE_MAX - sizeof(tv_array) - TVGC_CELL_SIZE) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        return;
    }

    tv_array *arr = alloc_byte_array(core, n);
    if (!arr || (n && csprng_fill(arr->data, n) != 0)) {
        TV_FFI_SET_PTR(core, args, 0, NULL); return;
    }
    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_crypto_sha256(tv_core *core, tv_reg *args) {
    size_t dlen; const uint8_t *data = read_byte_array(args, 0, &dlen);
    tv_array *out = alloc_byte_array(core, 32);
    if (!out) { tvffi_host->fail(core, TV_ERR_FFI_ERROR, "crypto_sha256: out of memory"); return; }
    SHA256_CTX ctx;
    sha256_init(&ctx);
    if (data) sha256_update(&ctx, data, dlen);
    sha256_final(&ctx, out->data);
    TV_FFI_SET_PTR(core, args, 0, out);
}

static void ffi_crypto_sha512(tv_core *core, tv_reg *args) {
    size_t dlen; const uint8_t *data = read_byte_array(args, 0, &dlen);
    tv_array *out = alloc_byte_array(core, 64);
    if (!out) { tvffi_host->fail(core, TV_ERR_FFI_ERROR, "crypto_sha512: out of memory"); return; }
    sha512_ctx ctx;
    sha512_init(&ctx);
    if (data) sha512_update(&ctx, data, dlen);
    sha512_final(&ctx, out->data);
    TV_FFI_SET_PTR(core, args, 0, out);
}

static void ffi_crypto_sha1(tv_core *core, tv_reg *args) {
    size_t dlen; const uint8_t *data = read_byte_array(args, 0, &dlen);
    tv_array *out = alloc_byte_array(core, 20);
    if (!out) { tvffi_host->fail(core, TV_ERR_FFI_ERROR, "crypto_sha1: out of memory"); return; }
    SHA1_CTX ctx;
    sha1_init(&ctx);
    if (data) sha1_update(&ctx, data, dlen);
    sha1_final(&ctx, out->data);
    TV_FFI_SET_PTR(core, args, 0, out);
}

static void ffi_crypto_md5(tv_core *core, tv_reg *args) {
    size_t dlen; const uint8_t *data = read_byte_array(args, 0, &dlen);
    tv_array *out = alloc_byte_array(core, 16);
    if (!out) { tvffi_host->fail(core, TV_ERR_FFI_ERROR, "crypto_md5: out of memory"); return; }
    MD5_CTX ctx;
    md5_init(&ctx);
    if (data) md5_update(&ctx, data, dlen);
    md5_final(&ctx, out->data);
    TV_FFI_SET_PTR(core, args, 0, out);
}

static void sha256_init_wrap(void *ctx)                                  { sha256_init((SHA256_CTX*)ctx); }
static void sha256_update_wrap(void *ctx, const uint8_t *d, size_t len) { sha256_update((SHA256_CTX*)ctx, d, len); }
static void sha256_final_wrap(void *ctx, uint8_t *h)                    { sha256_final((SHA256_CTX*)ctx, h); }

static void ffi_crypto_hmac_sha256(tv_core *core, tv_reg *args) {
    size_t klen, dlen;
    const uint8_t *key  = read_byte_array(args, 0, &klen);
    const uint8_t *data = read_byte_array(args, 1, &dlen);
    tv_array *out = alloc_byte_array(core, 32);
    if (!out) { tvffi_host->fail(core, TV_ERR_FFI_ERROR, "crypto_hmac_sha256: out of memory"); return; }
    SHA256_CTX ctx;
    hmac_generic(key, klen, data, dlen, out->data,
                 &ctx, sha256_init_wrap, sha256_update_wrap, sha256_final_wrap,
                 64, 32);
    TV_FFI_SET_PTR(core, args, 0, out);
}

static void sha512_init_wrap(void *ctx)                                  { sha512_init((sha512_ctx*)ctx); }
static void sha512_update_wrap(void *ctx, const uint8_t *d, size_t len) { sha512_update((sha512_ctx*)ctx, d, len); }
static void sha512_final_wrap(void *ctx, uint8_t *h)                    { sha512_final((sha512_ctx*)ctx, h); }

static void ffi_crypto_hmac_sha512(tv_core *core, tv_reg *args) {
    size_t klen, dlen;
    const uint8_t *key  = read_byte_array(args, 0, &klen);
    const uint8_t *data = read_byte_array(args, 1, &dlen);
    tv_array *out = alloc_byte_array(core, 64);
    if (!out) { tvffi_host->fail(core, TV_ERR_FFI_ERROR, "crypto_hmac_sha512: out of memory"); return; }
    sha512_ctx ctx;
    hmac_generic(key, klen, data, dlen, out->data,
                 &ctx, sha512_init_wrap, sha512_update_wrap, sha512_final_wrap,
                 128, 64);
    TV_FFI_SET_PTR(core, args, 0, out);
}

static void ffi_crypto_xxh3(tv_core *core, tv_reg *args) {
    size_t len; const uint8_t *data = read_byte_array(args, 0, &len);
    args[0].u64 = (uint64_t)XXH3_64bits(data ? data : (const uint8_t *)"", data ? len : 0);
}

static void ffi_crypto_xxh3_str(tv_core *core, tv_reg *args) {
    size_t len; const uint8_t *data = read_str_bytes(args, 0, &len);
    args[0].u64 = (uint64_t)XXH3_64bits(data ? data : (const uint8_t *)"", data ? len : 0);
}

static void ffi_crypto_constant_eq(tv_core *core, tv_reg *args) {
    size_t alen, blen;
    const uint8_t *a = read_byte_array(args, 0, &alen);
    const uint8_t *b = read_byte_array(args, 1, &blen);

    if (alen != blen) { args[0].u64 = 0; return; }
    if (alen == 0) { args[0].u64 = 1; return; }
    if (!a || !b) { args[0].u64 = 0; return; }

    int result;
    switch (alen) {
        case 16: result = crypto_verify16(a, b); break;
        case 32: result = crypto_verify32(a, b); break;
        case 64: result = crypto_verify64(a, b); break;
        default:
            result = 0;
            for (size_t i = 0; i < alen; i++) result |= (a[i] ^ b[i]);
            break;
    }
    args[0].u64 = (result == 0) ? 1 : 0;
}



static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "crypto_random_bytes",  0, 1, 1 }, ffi_crypto_random_bytes  },
    { 1, 0, { "crypto_sha256",        0, 1, 1 }, ffi_crypto_sha256        },
    { 2, 0, { "crypto_sha512",        0, 1, 1 }, ffi_crypto_sha512        },
    { 3, 0, { "crypto_sha1",          0, 1, 1 }, ffi_crypto_sha1          },
    { 4, 0, { "crypto_md5",           0, 1, 1 }, ffi_crypto_md5           },
    { 5, 0, { "crypto_hmac_sha256",   0, 2, 1 }, ffi_crypto_hmac_sha256   },
    { 6, 0, { "crypto_hmac_sha512",   0, 2, 1 }, ffi_crypto_hmac_sha512   },
    { 7, 0, { "crypto_xxh3",          0, 1, 1 }, ffi_crypto_xxh3          },
    { 8, 0, { "crypto_xxh3_str",      0, 1, 1 }, ffi_crypto_xxh3_str      },
    { 9, 0, { "crypto_constant_eq",   0, 2, 1 }, ffi_crypto_constant_eq   },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdcrypto",
    .num_methods  = 10,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
