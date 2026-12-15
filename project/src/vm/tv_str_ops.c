
#include "tv_compat.h"
#include "tv_str_ops.h"
#include "tv_malloc.h"
#include "tv_utf8.h"
#include "tvgc.h"
#include "tv_str_intern_inline.h"
#include "tvobj.h"
#include "tvloader.h"
#include "tvgc_core.h"
#include "vm_asm.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <errno.h>



#ifdef TV_INTERN_STATS
uint64_t tv_intern_probes, tv_intern_phits, tv_intern_allocs;
uint64_t tv_intern_maxcoll, tv_intern_densed;
#define TV_ISTAT_INC(c) ((c)++)
#define TV_ISTAT_MAX(c, v) ((c) = (uint64_t)(v) > (c) ? (uint64_t)(v) : (c))
#else
#define TV_ISTAT_INC(c) ((void)0)
#define TV_ISTAT_MAX(c, v) ((void)0)
#endif

uint32_t tv_str_hash(const uint8_t* d, uint64_t len) {
    return tv_str_fast_hash(d, len);
}

#define TV_STR_MAXCOLL 32
static uint32_t tv_str_hash_dense(const uint8_t* d, uint64_t len) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (len * 0xff51afd7ed558ccdull);
    for (uint64_t i = 0; i < len; i++) { h ^= d[i]; h *= 0x100000001b3ull; }
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ull; h ^= h >> 29;
    return (uint32_t)h;
}

uint32_t tv_gc_str_hash(tv_gc* gc, const uint8_t* d, uint64_t len) {
    return gc->strhash_dense ? tv_str_hash_dense(d, len) : tv_str_hash(d, len);
}

#define TV_INTERN_MINCAP 1024u
#define TV_INTERN_MAXCAP (1u << 26)

static tv_string** tv_intern_alloc(uint32_t cap, uint8_t** ctl) {
    tv_string** tab = TV_MALLOC((size_t)cap * (sizeof(tv_string*) + 1));
    *ctl = (uint8_t*)(tab + cap);
    memset(*ctl, TV_ISTR_EMPTY, cap);
    return tab;
}

static uint32_t tv_intern_place(tv_string** tab, uint8_t* ctl, uint32_t cap, tv_string* s) {
    uint32_t gmask = (cap >> 3) - 1;
    uint32_t g = (s->hash >> 7) & gmask, step = 0;
    for (;;) {
        uint64_t m = tv_istr_group(ctl, g) & TV_ISTR_MSB;
        if (m) {
            uint32_t i = tv_istr_slot(g, m);
            uint32_t reused = ctl[i] == TV_ISTR_DELETED;
            ctl[i] = (uint8_t)(s->hash & 0x7F);
            tab[i] = s;
            return reused;
        }
        g = (g + ++step) & gmask;
    }
}

static void tv_intern_rebuild(tv_gc* gc, uint32_t newcap) {
    uint8_t* nctl;
    tv_string** nt = tv_intern_alloc(newcap, &nctl);
    uint32_t g, groups = gc->strtab_size >> 3;
    for (g = 0; g < groups; g++) {
        uint64_t m = ~tv_istr_group(gc->strctl, g) & TV_ISTR_MSB;
        for (; m; m &= m - 1)
            tv_intern_place(nt, nctl, newcap, gc->strtab[tv_istr_slot(g, m)]);
    }
    TV_FREE(gc->strtab);
    gc->strtab = nt;
    gc->strctl = nctl;
    gc->strtab_size = newcap;
    gc->strtab_tombs = 0;
}

static int tv_intern_make_room(tv_gc* gc) {
    uint32_t cap = gc->strtab_size;
    if (gc->strtab_count > cap / 16 * 7) {
        if (cap < TV_INTERN_MAXCAP) cap *= 2;
        else if (!gc->strtab_tombs) return 0;
    }
    tv_intern_rebuild(gc, cap);
    return 1;
}

tv_string* tv_str_intern_probe(tv_gc* gc, const uint8_t* d, uint64_t len, uint32_t h) {
    return tv_istr_probe(gc, d, len, h);
}

static void tv_intern_rehash_dense(tv_gc* gc) {
    uint32_t g, groups = gc->strtab_size >> 3;
    gc->strhash_dense = 1;
    { static _Atomic int cached_tr = -1;
      int tr = atomic_load_explicit(&cached_tr, memory_order_relaxed);
      if (tr < 0) {
          const char* e = getenv("TV_INTERN_TRACE");
          tr = (e && e[0] == '1') ? 1 : 0;
          atomic_store_explicit(&cached_tr, tr, memory_order_relaxed);
      }
      if (tr) fprintf(stderr, "intern: dense hashing on (%u collisions, %u entries)\n",
                      (unsigned)gc->probe_coll, (unsigned)gc->strtab_count); }
    TV_ISTAT_INC(tv_intern_densed);
    for (g = 0; g < groups; g++) {
        uint64_t m = ~tv_istr_group(gc->strctl, g) & TV_ISTR_MSB;
        for (; m; m &= m - 1) {
            tv_string* s = gc->strtab[tv_istr_slot(g, m)];
            s->hash = tv_str_hash_dense(s->data, s->len);
        }
    }
    tv_intern_rebuild(gc, gc->strtab_size);
}


void tv_str_intern_insert(tv_gc* gc, tv_string* s) {
    TV_ISTAT_INC(tv_intern_allocs);
    if (!gc->strtab) {
        gc->strtab = tv_intern_alloc(TV_INTERN_MINCAP, &gc->strctl);
        gc->strtab_size = TV_INTERN_MINCAP;
        gc->strtab_count = 0;
        gc->strtab_tombs = 0;
    }
    TV_ISTAT_MAX(tv_intern_maxcoll, gc->probe_coll);
    if (TV_UNLIKELY(gc->probe_coll > TV_STR_MAXCOLL) && !gc->strhash_dense) {
        tv_intern_rehash_dense(gc);
        s->hash = tv_str_hash_dense(s->data, s->len);
    }
    if (TV_UNLIKELY(gc->strtab_count + gc->strtab_tombs >= gc->strtab_size / 8 * 7)
        && !tv_intern_make_room(gc))
        return;
    gc->strtab_tombs -= tv_intern_place(gc->strtab, gc->strctl, gc->strtab_size, s);
    gc->strtab_count++;
}

tv_string* tv_str_intern_new(tv_gc* gc, const uint8_t* d, uint64_t len) {
    uint32_t h = tv_istr_hash(gc, d, len);
    tv_string* s = tv_istr_probe(gc, d, len, h);
    if (s) return s;
    s = (tv_string*)tv_gc_alloc(gc, sizeof(tv_string) + len + 1, TV_OBJ_STRING);
    if (!s) return NULL;
    s->len = len;
    s->char_count = tv_utf8_codepoint_count(d, len);
    s->data = (uint8_t*)(s + 1);
    memcpy(s->data, d, len);
    s->data[len] = '\0';
    s->hash = h;
    tv_str_intern_insert(gc, s);
    return s;
}

int tv_str_from_bytes(tv_gc* gc, const uint8_t* d, uint64_t len, uint8_t mode, tv_string** out) {
    *out = NULL;
    if (len == 0 || tv_utf8_is_valid(d, len)) {
        *out = tv_str_intern_new(gc, len ? d : (const uint8_t*)"", len);
        return *out ? 0 : -1;
    }
    if (mode == 1) return 0;
    uint64_t rlen = tv_utf8_repair_len(d, len);
    uint8_t* buf = (uint8_t*)TV_MALLOC((size_t)rlen);
    if (!buf) return -1;
    rlen = tv_utf8_repair_into(buf, d, len);
    *out = tv_str_intern_new(gc, buf, rlen);
    TV_FREE(buf);
    return *out ? 0 : -1;
}

static tv_string* tv_str_intern_finish(tv_gc* gc, tv_string* s) {
    (void)gc;
    if (!s) return NULL;
    s->hash = 0;
    return s;
}

#ifdef TV_INTERN_STATS
static uint64_t tv_intern_nsweep, tv_intern_walked, tv_intern_freed;
__attribute__((destructor)) static void tv_intern_stats_dump(void) {
    fprintf(stderr, "[intern] sweeps=%llu walked=%llu freed=%llu probes=%llu hits=%llu allocs=%llu maxcoll=%llu densed=%llu\n",
	    (unsigned long long)tv_intern_nsweep, (unsigned long long)tv_intern_walked,
	    (unsigned long long)tv_intern_freed, (unsigned long long)tv_intern_probes,
	    (unsigned long long)tv_intern_phits, (unsigned long long)tv_intern_allocs,
	    (unsigned long long)tv_intern_maxcoll, (unsigned long long)tv_intern_densed);
}
#endif
void tv_str_intern_sweep(tv_gc* gc) {
    uint32_t g, groups;
    if (!gc->strtab) return;
    TV_ISTAT_INC(tv_intern_nsweep);
    groups = gc->strtab_size >> 3;
    for (g = 0; g < groups; g++) {
        uint64_t grp = tv_istr_group(gc->strctl, g);
        uint64_t m = ~grp & TV_ISTR_MSB;
        uint8_t freed = tv_istr_match_empty(grp) ? TV_ISTR_EMPTY : TV_ISTR_DELETED;
        for (; m; m &= m - 1) {
            uint32_t i = tv_istr_slot(g, m);
            TV_ISTAT_INC(tv_intern_walked);
            if (tvgc_is_dead(gc, gc->strtab[i])) {
                TV_ISTAT_INC(tv_intern_freed);
                gc->strtab_count--;
                gc->strctl[i] = freed;
                gc->strtab_tombs += freed == TV_ISTR_DELETED;
            }
        }
    }
}


static const void* tv_memmem(const void* haystack, size_t hlen,
                             const void* needle, size_t nlen) {
    if (nlen == 0) return haystack;
    if (nlen > hlen) return NULL;
    const uint8_t* s = (const uint8_t*)haystack;
    const uint8_t* n = (const uint8_t*)needle;
    int c = n[0];
    size_t plen = nlen - 1;
    size_t slen = hlen - plen;
    while (slen) {
        const uint8_t* q = (const uint8_t*)memchr(s, c, slen);
        if (!q) break;
        if (plen == 0 || memcmp(q + 1, n + 1, plen) == 0) return q;
        q++;
        slen -= (size_t)(q - s);
        s = q;
    }
    return NULL;
}

uint8_t* tv_core_catbuf(tv_core* core, uint64_t need) {
    tv_sbuf* sb = &core->catbuf;
    uint64_t cap = (uint64_t)(sb->e - sb->b);
    if (cap < need || !sb->b) {
        uint64_t ncap = cap ? cap : 256;
        char* nb;
        while (ncap < need) ncap <<= 1;
        nb = (char*)TV_REALLOC(sb->b, ncap);
        if (!nb) return NULL;
        sb->b = nb; sb->e = nb + ncap;
    }
    return (uint8_t*)sb->b;
}


static const char* unary_names[] = {
    [STR_SUB_LENGTH]       = "LENGTH",
    [STR_SUB_BYTES_LEN]    = "BYTES_LEN",
    [STR_SUB_TO_LOWER]     = "TO_LOWER",
    [STR_SUB_TO_UPPER]     = "TO_UPPER",
    [STR_SUB_CAPITALIZE]   = "CAPITALIZE",
    [STR_SUB_TRIM]         = "TRIM",
    [STR_SUB_TRIM_START]   = "TRIM_START",
    [STR_SUB_TRIM_END]     = "TRIM_END",
    [STR_SUB_IS_EMPTY]     = "IS_EMPTY",
    [STR_SUB_IS_BLANK]     = "IS_BLANK",
    [STR_SUB_REVERSE]      = "REVERSE",
    [STR_SUB_CLONE]        = "CLONE",
    [STR_SUB_TO_BYTES]     = "TO_BYTES",
    [STR_SUB_TO_INT]       = "TO_INT",
    [STR_SUB_TO_UINT]      = "TO_UINT",
    [STR_SUB_TO_FLOAT]     = "TO_FLOAT",
    [STR_SUB_TO_BOOL]      = "TO_BOOL",
    [STR_SUB_HASH_CODE]    = "HASH_CODE",
    [STR_SUB_IS_VALID_UTF8] = "IS_VALID_UTF8",
    [STR_SUB_SWAP_CASE]    = "SWAP_CASE",
    [STR_SUB_TO_TITLE]     = "TO_TITLE",
    [STR_SUB_IS_ALPHA]     = "IS_ALPHA",
    [STR_SUB_IS_DIGIT]     = "IS_DIGIT",
    [STR_SUB_IS_ALNUM]     = "IS_ALNUM",
    [STR_SUB_IS_LOWER]     = "IS_LOWER",
    [STR_SUB_IS_UPPER]     = "IS_UPPER",
    [STR_SUB_IS_SPACE]     = "IS_SPACE",
    [STR_SUB_IS_ASCII]     = "IS_ASCII",
    [STR_SUB_IS_PRINTABLE] = "IS_PRINTABLE",
    [STR_SUB_SPLIT_WORDS]  = "SPLIT_WORDS",
    [STR_SUB_CSTR]         = "CSTR",
    [STR_SUB_DETACH]       = "DETACH",
    [STR_SUB_MESSAGE_COPY] = "MESSAGE_COPY",
};

static const char* binary_names[] = {
    [STR_SUB_CHAR_AT]      = "CHAR_AT",
    [STR_SUB_CHAR_CODE_AT] = "CHAR_CODE_AT",
    [STR_SUB_AT]           = "AT",
    [STR_SUB_BYTE_AT]      = "BYTE_AT",
    [STR_SUB_INDEX_OF]     = "INDEX_OF",
    [STR_SUB_LAST_INDEX]   = "LAST_INDEX_OF",
    [STR_SUB_CONTAINS]     = "CONTAINS",
    [STR_SUB_STARTS_WITH]  = "STARTS_WITH",
    [STR_SUB_ENDS_WITH]    = "ENDS_WITH",
    [STR_SUB_SPLIT]        = "SPLIT",
    [STR_SUB_REPEAT]       = "REPEAT",
    [STR_SUB_COMPARE_TO]   = "COMPARE_TO",
    [STR_SUB_COUNT]        = "COUNT",
    [STR_SUB_REMOVE]       = "REMOVE",
    [STR_SUB_SUBSTR]       = "SUBSTR",
    [STR_SUB_TRUNCATE]     = "TRUNCATE",
    [STR_SUB_PAD_START]    = "PAD_START",
    [STR_SUB_PAD_END]      = "PAD_END",
    [STR_SUB_JOIN]         = "JOIN",
    [STR_SUB_CP_AT_BYTE]   = "CP_AT_BYTE",
};

const char* tv_str_unary_name(uint8_t sub) {
    if (sub < STR_SUB_UNARY_COUNT) return unary_names[sub];
    return NULL;
}

const char* tv_str_binary_name(uint8_t sub) {
    if (sub < STR_SUB_BINARY_COUNT) return binary_names[sub];
    return NULL;
}


static inline int is_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r'
        || c == '\f' || c == '\v';
}



static int64_t tv_str_is_blank_pure(const tv_string* s) {
    for (uint64_t i = 0; i < s->len; i++)
        if (!is_ws(s->data[i])) return 0;
    return 1;
}
static int64_t tv_str_is_alpha_pure(const tv_string* s) {
    if (s->len == 0) return 0;
    for (uint64_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return 0;
    }
    return 1;
}
static int64_t tv_str_is_digit_pure(const tv_string* s) {
    if (s->len == 0) return 0;
    for (uint64_t i = 0; i < s->len; i++)
        if (s->data[i] < '0' || s->data[i] > '9') return 0;
    return 1;
}
static int64_t tv_str_to_bool_pure(const tv_string* s) {
    return (s->len == 4 &&
            s->data[0] == 't' && s->data[1] == 'r' &&
            s->data[2] == 'u' && s->data[3] == 'e') ? 1 : 0;
}
static double tv_str_to_float_pure(const tv_string* s) {
    char* endp;
    double val;
    errno = 0;
    val = strtod((const char*)s->data, &endp);
    if (endp == (const char*)s->data || errno == ERANGE) return 0.0;
    return val;
}

static int64_t tv_str_to_int_pure(const tv_string* src);

static tv_struct* detach_struct(tv_core* core, const tv_struct* s) {
    tv_loaded_struct_shape* shape = &core->program->struct_shapes[s->shape_id];
    tv_struct* copy = tv_asm_struct_alloc(core->gc, core->program, s->shape_id);
    if (!copy) return NULL;
    memcpy(copy->data, s->data, shape->data_size);
    if (shape->nullbm_bytes) memcpy(tv_struct_nullbm(copy), tv_struct_nullbm((tv_struct*)s), shape->nullbm_bytes);
    return copy;
}

/* A fresh `when` result arrives as a foreign reference into the owner's heap; this is the asker's
 * own copy of it, in the three shapes the checker admits. No cycle runs while it is half built. */
static void* detach_copy(tv_core* core, void* obj) {
    tv_gc* gc = core->gc;
    int type = ((tv_obj_header*)obj)->type;
    int64_t trip = gc->alloc_trip; uint8_t stress = gc->in_stress;
    uint64_t before = gc->cells_allocated;
    gc->alloc_trip = INT64_MAX / 2; gc->in_stress = 1;
    void* res = NULL;
    if (type == TV_OBJ_STRUCT || type == TV_OBJ_STRUCT_PTR) {
        res = detach_struct(core, (tv_struct*)obj);
    } else {
        tv_array* src = (tv_array*)obj;
        tv_array* copy = (tv_array*)tv_asm_arr_slice(core, src, 0, src->len);
        res = copy;
        if (copy && src->isptr) {
            uintptr_t* to = (uintptr_t*)copy->data;
            for (uint64_t i = 0; i < src->len && res; i++) {
                if (!to[i]) continue;
                to[i] = (uintptr_t)detach_struct(core, (const tv_struct*)to[i]);
                if (!to[i]) res = NULL;
            }
        }
    }
    gc->in_stress = stress;
    gc->alloc_trip = trip - (int64_t)(gc->cells_allocated - before);
    if (gc->state != TVGC_PHASE_PAUSE || gc->alloc_trip <= 0) core->safepoint_counter = 1;
    return res;
}

int tv_str_unary_dispatch(tv_core* core, uint8_t sub, uint8_t dest, tv_string* src) {
    if (TV_UNLIKELY(!src)) { tv_set_null_deref_error(core, NULL); return -1; }
    tv_reg* R = core->base;

    switch (sub) {

    case STR_SUB_LENGTH:
        R[dest].i64 = (int64_t)src->char_count;
        return 0;

    case STR_SUB_BYTES_LEN:
        R[dest].i64 = (int64_t)src->len;
        return 0;

    case STR_SUB_TO_LOWER: {
        uint8_t* buf = tv_core_catbuf(core, src->len);
        if (!buf) return -1;
        for (uint64_t i = 0; i < src->len; i++) {
            uint8_t c = src->data[i];
            buf[i] = (c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32) : c;
        }
        tv_string* res = tv_str_intern_new(core->gc, buf, src->len);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_TO_UPPER: {
        uint8_t* buf = tv_core_catbuf(core, src->len);
        if (!buf) return -1;
        for (uint64_t i = 0; i < src->len; i++) {
            uint8_t c = src->data[i];
            buf[i] = (c >= 'a' && c <= 'z') ? (uint8_t)(c - 32) : c;
        }
        tv_string* res = tv_str_intern_new(core->gc, buf, src->len);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_CAPITALIZE: {
        uint8_t* buf = tv_core_catbuf(core, src->len);
        if (!buf) return -1;
        memcpy(buf, src->data, (size_t)src->len);
        if (src->len > 0) {
            uint8_t c = buf[0];
            if (c >= 'a' && c <= 'z') buf[0] = c - 32;
        }
        tv_string* res = tv_str_intern_new(core->gc, buf, src->len);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_TRIM: {
        uint64_t start = 0, end = src->len;
        while (start < end && is_ws(src->data[start])) start++;
        while (end > start && is_ws(src->data[end - 1])) end--;
        tv_string* res = tv_string_new_copy(core, src->data + start, (size_t)(end - start));
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_TRIM_START: {
        uint64_t start = 0;
        while (start < src->len && is_ws(src->data[start])) start++;
        tv_string* res = tv_string_new_copy(core, src->data + start, (size_t)(src->len - start));
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_TRIM_END: {
        uint64_t end = src->len;
        while (end > 0 && is_ws(src->data[end - 1])) end--;
        tv_string* res = tv_string_new_copy(core, src->data, (size_t)end);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_IS_EMPTY:
        R[dest].i64 = (src->len == 0) ? 1 : 0;
        return 0;

    case STR_SUB_IS_BLANK:
        R[dest].i64 = tv_str_is_blank_pure(src);
        return 0;

    case STR_SUB_REVERSE: {
        if (src->len == src->char_count) {
            uint8_t* buf = tv_core_catbuf(core, src->len);
            if (!buf) return -1;
            for (uint64_t i = 0; i < src->len; i++)
                buf[i] = src->data[src->len - 1 - i];
            tv_string* res = tv_str_intern_new(core->gc, buf, src->len);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
        } else {
            uint8_t* buf = (uint8_t*)TV_MALLOC((size_t)src->len);
            if (!buf) return -1;
            uint64_t pos = src->len;
            const uint8_t* p = src->data;
            const uint8_t* end = src->data + src->len;
            while (pos > 3) {
                uint64_t cp_len = (uint64_t)tv_utf8_seq_len(*p);
                pos -= cp_len;
                memcpy(buf + pos, p, cp_len);
                p += cp_len;
            }
            while (p < end) {
                const uint8_t* next = tv_utf8_next(p, end);
                uint64_t cp_len = (uint64_t)(next - p);
                pos -= cp_len;
                memcpy(buf + pos, p, cp_len);
                p = next;
            }
            tv_string* res = tv_string_new_copy(core, buf, (size_t)src->len);
            TV_FREE(buf);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
        }
        return 0;
    }

    case STR_SUB_DETACH: {
        void* res = detach_copy(core, src);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_CLONE: {
        tv_string* res = tv_string_new_copy(core, src->data, (size_t)src->len);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_TO_BYTES: {
        tv_array* arr = tv_array_new_u8_copy(core, src->data, (size_t)src->len);
        if (!arr) return -1;
        R[dest].ptr = (uintptr_t)arr;
        return 0;
    }

    case STR_SUB_TO_INT: {
        R[dest].i64 = tv_str_to_int_pure(src);
        return 0;
    }

    case STR_SUB_TO_UINT: {
        char* endp;
        errno = 0;
        unsigned long long val = strtoull((const char*)src->data, &endp, 10);
        if (endp == (const char*)src->data || errno == ERANGE) {
            R[dest].u64 = 0;
        } else {
            R[dest].u64 = (uint64_t)val;
        }
        return 0;
    }

    case STR_SUB_TO_FLOAT:
        R[dest].f64 = tv_str_to_float_pure(src);
        return 0;

    case STR_SUB_TO_BOOL:
        R[dest].i64 = tv_str_to_bool_pure(src);
        return 0;

    case STR_SUB_HASH_CODE: {
        uint64_t h = 14695981039346656037ULL;
        for (uint64_t i = 0; i < src->len; i++) {
            h ^= src->data[i];
            h *= 1099511628211ULL;
        }
        R[dest].u64 = h;
        return 0;
    }

    case STR_SUB_IS_VALID_UTF8:
        R[dest].i64 = tv_utf8_is_valid(src->data, src->len);
        return 0;

    case STR_SUB_SWAP_CASE: {
        uint8_t* buf = tv_core_catbuf(core, src->len);
        if (!buf) return -1;
        for (uint64_t i = 0; i < src->len; i++) {
            uint8_t c = src->data[i];
            if (c >= 'A' && c <= 'Z') buf[i] = c + 32;
            else if (c >= 'a' && c <= 'z') buf[i] = c - 32;
            else buf[i] = c;
        }
        tv_string* res = tv_str_intern_new(core->gc, buf, src->len);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_TO_TITLE: {
        uint8_t* buf = tv_core_catbuf(core, src->len);
        if (!buf) return -1;
        int at_boundary = 1;
        for (uint64_t i = 0; i < src->len; i++) {
            uint8_t c = src->data[i];
            if (is_ws(c)) {
                at_boundary = 1;
            } else if (at_boundary) {
                if (c >= 'a' && c <= 'z') c = c - 32;
                at_boundary = 0;
            } else {
                if (c >= 'A' && c <= 'Z') c = c + 32;
            }
            buf[i] = c;
        }
        tv_string* res = tv_str_intern_new(core->gc, buf, src->len);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_IS_ALPHA:
        R[dest].i64 = tv_str_is_alpha_pure(src);
        return 0;

    case STR_SUB_IS_DIGIT:
        R[dest].i64 = tv_str_is_digit_pure(src);
        return 0;

    case STR_SUB_IS_ALNUM: {
        int ok = (src->len > 0);
        for (uint64_t i = 0; i < src->len && ok; i++) {
            uint8_t c = src->data[i];
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9'))) ok = 0;
        }
        R[dest].i64 = ok;
        return 0;
    }

    case STR_SUB_IS_LOWER: {
        int ok = (src->len > 0);
        for (uint64_t i = 0; i < src->len && ok; i++) {
            uint8_t c = src->data[i];
            if (c >= 'A' && c <= 'Z') ok = 0;
        }
        R[dest].i64 = ok;
        return 0;
    }

    case STR_SUB_IS_UPPER: {
        int ok = (src->len > 0);
        for (uint64_t i = 0; i < src->len && ok; i++) {
            uint8_t c = src->data[i];
            if (c >= 'a' && c <= 'z') ok = 0;
        }
        R[dest].i64 = ok;
        return 0;
    }

    case STR_SUB_IS_SPACE: {
        int ok = (src->len > 0);
        for (uint64_t i = 0; i < src->len && ok; i++) {
            if (!is_ws(src->data[i])) ok = 0;
        }
        R[dest].i64 = ok;
        return 0;
    }

    case STR_SUB_IS_ASCII: {
        int ok = 1;
        for (uint64_t i = 0; i < src->len && ok; i++) {
            if (src->data[i] >= 0x80) ok = 0;
        }
        R[dest].i64 = ok;
        return 0;
    }

    case STR_SUB_IS_PRINTABLE: {
        int ok = (src->len > 0);
        for (uint64_t i = 0; i < src->len && ok; i++) {
            uint8_t c = src->data[i];
            if (c < 0x20 || c == 0x7F) ok = 0;
        }
        R[dest].i64 = ok;
        return 0;
    }

    case STR_SUB_SPLIT_WORDS: {
        uint64_t count = 0;
        int in_word = 0;
        for (uint64_t i = 0; i < src->len; i++) {
            if (is_ws(src->data[i])) {
                in_word = 0;
            } else if (!in_word) {
                in_word = 1;
                count++;
            }
        }

        size_t arr_total = sizeof(tv_array) + count * sizeof(uintptr_t);
        tv_array* arr = (tv_array*)tv_gc_alloc(core->gc, arr_total, TV_OBJ_ARRAY_PTR);
        if (!arr) return -1;
        arr->len = count;
        arr->cap = count;
        arr->isptr = 1;
        arr->esize = sizeof(uintptr_t);
        arr->ext_flags = 0;
        arr->nullbm = NULL;
        arr->data = (uint8_t*)(arr + 1);

        uintptr_t* elems = (uintptr_t*)arr->data;
        memset(elems, 0, count * sizeof(uintptr_t));
        R[dest].ptr = (uintptr_t)arr;
        uint64_t wi = 0;
        const uint8_t* ws = NULL;
        in_word = 0;
        for (uint64_t i = 0; i <= src->len; i++) {
            int w = (i < src->len && !is_ws(src->data[i]));
            if (w && !in_word) {
                ws = src->data + i;
                in_word = 1;
            } else if (!w && in_word) {
                size_t wlen = (size_t)(src->data + i - ws);
                tv_string* word = tv_string_new_copy(core, ws, wlen);
                if (!word) return -1;
                elems[wi++] = (uintptr_t)word;
                tv_gc_write_barrier_ptr(core->gc, arr, (void*)word);
                in_word = 0;
            }
        }
        return 0;
    }

    case STR_SUB_CSTR:
        R[dest].ptr = (uintptr_t)src->data;
        return 0;

    default:
        fprintf(stderr, "typev: STR_OP unknown unary sub-op %u\n", sub);
        return -1;
    }
}


static inline void get_str_arg(tv_reg arg, uint8_t mode,
                               const uint8_t** out_data, uint64_t* out_len) {
    if (mode == 1) {
        tv_string* s = (tv_string*)arg.ptr;
        *out_data = s->data;
        *out_len  = s->len;
    } else {
        tv_loaded_string* ls = (tv_loaded_string*)arg.ptr;
        *out_data = (const uint8_t*)ls->data;
        *out_len  = ls->length;
    }
}

static inline int64_t get_int_arg(tv_reg arg, uint8_t mode) {
    if (mode == 2) return (int64_t)arg.u64;
    return arg.i64;
}

static int64_t tv_str_starts_with_bytes(const tv_string* str, const uint8_t* nd, uint64_t nlen) {
    return (nlen <= str->len && memcmp(str->data, nd, nlen) == 0) ? 1 : 0;
}
static int64_t tv_str_ends_with_bytes(const tv_string* str, const uint8_t* nd, uint64_t nlen) {
    return (nlen <= str->len &&
            memcmp(str->data + str->len - nlen, nd, nlen) == 0) ? 1 : 0;
}
static int64_t tv_str_contains_bytes(const tv_string* str, const uint8_t* nd, uint64_t nlen) {
    return tv_memmem(str->data, str->len, nd, nlen) ? 1 : 0;
}
static int64_t tv_str_index_of_bytes(const tv_string* str, const uint8_t* nd, uint64_t nlen) {
    const void* found = tv_memmem(str->data, str->len, nd, nlen);
    if (!found) return -1;
    { uint64_t byte_off = (uint64_t)((const uint8_t*)found - str->data);
      return (str->len == str->char_count)
          ? (int64_t)byte_off
          : (int64_t)tv_utf8_byte_to_cp(str->data, byte_off); }
}
static int64_t tv_str_last_index_bytes(const tv_string* str, const uint8_t* nd, uint64_t nlen) {
    if (nlen > str->len) return -1;
    { uint64_t last = (uint64_t)-1;
      if (nlen == 0) {
          last = str->len;
      } else {
          const uint8_t* p = str->data;
          size_t rem = str->len;
          const void* q;
          while (rem >= nlen && (q = tv_memmem(p, rem, nd, nlen)) != NULL) {
              last = (uint64_t)((const uint8_t*)q - str->data);
              p = (const uint8_t*)q + 1;
              rem = (size_t)(str->data + str->len - p);
          }
      }
      if (last == (uint64_t)-1) return -1;
      return (str->len == str->char_count)
          ? (int64_t)last
          : (int64_t)tv_utf8_byte_to_cp(str->data, last); }
}
static int64_t tv_str_compare_bytes(const tv_string* str, const uint8_t* od, uint64_t olen) {
    const uint8_t* sd = str->data;
    uint64_t slen = str->len;
    uint64_t min_len = slen < olen ? slen : olen;
    int cmp;
    if (sd == od)
        return slen < olen ? -1 : (slen > olen ? 1 : 0);
    if (min_len <= 16) {
        uint64_t i;
        for (i = 0; i < min_len; i++)
            if (sd[i] != od[i]) return sd[i] < od[i] ? -1 : 1;
        return slen < olen ? -1 : (slen > olen ? 1 : 0);
    }
    cmp = memcmp(sd, od, min_len);
    if (cmp == 0) {
        if (slen < olen) cmp = -1;
        else if (slen > olen) cmp = 1;
    } else {
        cmp = cmp < 0 ? -1 : 1;
    }
    return (int64_t)cmp;
}
static int64_t tv_str_to_int_pure(const tv_string* src) {
    char* endp;
    long long val;
    errno = 0;
    val = strtoll((const char*)src->data, &endp, 10);
    if (endp == (const char*)src->data || errno == ERANGE) return 0;
    return (int64_t)val;
}

static int64_t tv_str_char_code_at(const tv_string* str, int64_t idx) {
    if (idx < 0 || (uint64_t)idx >= str->char_count) return -1;
    if (str->len == str->char_count) return (int64_t)str->data[idx];
    {
        int64_t byte_off = tv_utf8_cp_to_byte(str->data, str->len, idx);
        uint32_t cp;
        if (byte_off < 0) return -1;
        tv_utf8_decode(str->data + byte_off, str->data + str->len, &cp);
        return (int64_t)cp;
    }
}


int tv_str_binary_dispatch(tv_core* core, uint8_t sub, uint8_t dest,
                           tv_string* str, tv_reg arg, uint8_t mode) {
    if (TV_UNLIKELY(!str)) { tv_set_null_deref_error(core, NULL); return -1; }
    tv_reg* R = core->base;

    switch (sub) {

    case STR_SUB_CHAR_AT: {
        int64_t idx = get_int_arg(arg, mode);
        if (idx < 0 || (uint64_t)idx >= str->char_count) {
            tv_string* res = tv_string_new_copy(core, NULL, 0);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }
        if (str->len == str->char_count) {
            tv_string* res = tv_string_new_copy(core, str->data + idx, 1);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
        } else {
            int64_t byte_off = tv_utf8_cp_to_byte(str->data, str->len, idx);
            if (byte_off < 0) {
                tv_string* res = tv_string_new_copy(core, NULL, 0);
                if (!res) return -1;
                R[dest].ptr = (uintptr_t)res;
            } else {
                const uint8_t* p = str->data + byte_off;
                const uint8_t* next = tv_utf8_next(p, str->data + str->len);
                size_t cp_bytes = (size_t)(next - p);
                tv_string* res = tv_string_new_copy(core, p, cp_bytes);
                if (!res) return -1;
                R[dest].ptr = (uintptr_t)res;
            }
        }
        return 0;
    }

    case STR_SUB_CP_AT_BYTE: {
        uint64_t off = (uint64_t)get_int_arg(arg, mode);
        if (off >= str->len) {
            tv_set_index_oob_error(core, NULL, off, str->len);
            return -1;
        }
        const uint8_t* p = str->data + off;
        const uint8_t* next = tv_utf8_next(p, str->data + str->len);
        tv_string* res = tv_string_new_copy(core, p, (size_t)(next - p));
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_CHAR_CODE_AT: {
        R[dest].i64 = tv_str_char_code_at(str, get_int_arg(arg, mode));
        return 0;
    }

    case STR_SUB_AT: {
        int64_t idx = get_int_arg(arg, mode);
        if (idx < 0) idx = (int64_t)str->char_count + idx;
        if (idx < 0 || (uint64_t)idx >= str->char_count) {
            tv_string* res = tv_string_new_copy(core, NULL, 0);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }
        if (str->len == str->char_count) {
            tv_string* res = tv_string_new_copy(core, str->data + idx, 1);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
        } else {
            int64_t byte_off = tv_utf8_cp_to_byte(str->data, str->len, idx);
            if (byte_off < 0) {
                tv_string* res = tv_string_new_copy(core, NULL, 0);
                if (!res) return -1;
                R[dest].ptr = (uintptr_t)res;
            } else {
                const uint8_t* p = str->data + byte_off;
                const uint8_t* next = tv_utf8_next(p, str->data + str->len);
                tv_string* res = tv_string_new_copy(core, p, (size_t)(next - p));
                if (!res) return -1;
                R[dest].ptr = (uintptr_t)res;
            }
        }
        return 0;
    }

    case STR_SUB_BYTE_AT: {
        int64_t idx = get_int_arg(arg, mode);
        if (idx < 0 || (uint64_t)idx >= str->len) {
            R[dest].i64 = -1;
        } else {
            R[dest].i64 = (int64_t)str->data[idx];
        }
        return 0;
    }

    case STR_SUB_INDEX_OF: {
        const uint8_t* ndata;
        uint64_t nlen;
        get_str_arg(arg, mode, &ndata, &nlen);
        R[dest].i64 = tv_str_index_of_bytes(str, ndata, nlen);
        return 0;
    }

    case STR_SUB_LAST_INDEX: {
        const uint8_t* ndata;
        uint64_t nlen;
        get_str_arg(arg, mode, &ndata, &nlen);
        R[dest].i64 = tv_str_last_index_bytes(str, ndata, nlen);
        return 0;
    }

    case STR_SUB_CONTAINS: {
        const uint8_t* ndata;
        uint64_t nlen;
        get_str_arg(arg, mode, &ndata, &nlen);
        R[dest].i64 = tv_str_contains_bytes(str, ndata, nlen);
        return 0;
    }

    case STR_SUB_STARTS_WITH: {
        const uint8_t* ndata;
        uint64_t nlen;
        get_str_arg(arg, mode, &ndata, &nlen);
        R[dest].i64 = tv_str_starts_with_bytes(str, ndata, nlen);
        return 0;
    }

    case STR_SUB_ENDS_WITH: {
        const uint8_t* ndata;
        uint64_t nlen;
        get_str_arg(arg, mode, &ndata, &nlen);
        R[dest].i64 = tv_str_ends_with_bytes(str, ndata, nlen);
        return 0;
    }

    case STR_SUB_SPLIT: {
        const uint8_t* ddata;
        uint64_t dlen;
        get_str_arg(arg, mode, &ddata, &dlen);

        uint64_t count = 1;
        if (dlen == 1) {
            const uint8_t* q = str->data;
            const uint8_t* end = str->data + str->len;
            uint8_t c0 = ddata[0];
            while (q < end && (q = memchr(q, c0, (size_t)(end - q))) != NULL) { count++; q++; }
        } else if (dlen > 1 && str->len >= dlen) {
            const uint8_t* p = str->data;
            const uint8_t* end = str->data + str->len;
            uint8_t c0 = ddata[0];
            while (p <= end - dlen) {
                if (*p == c0 && memcmp(p, ddata, dlen) == 0) {
                    count++;
                    p += dlen;
                } else {
                    p++;
                }
            }
        }

        size_t arr_total = sizeof(tv_array) + count * sizeof(uintptr_t);
        tv_array* arr = (tv_array*)tv_gc_alloc(core->gc, arr_total, TV_OBJ_ARRAY_PTR);
        if (!arr) return -1;
        arr->len = count;
        arr->cap = count;
        arr->isptr = 1;
        arr->esize = sizeof(uintptr_t);
        arr->ext_flags = 0;
        arr->nullbm = NULL;
        arr->data = (uint8_t*)(arr + 1);

        uintptr_t* elems = (uintptr_t*)arr->data;
        memset(elems, 0, count * sizeof(uintptr_t));
        R[dest].ptr = (uintptr_t)arr;
        if (dlen == 0) {
            tv_string* s = tv_string_new_copy(core, str->data, (size_t)str->len);
            if (!s) return -1;
            elems[0] = (uintptr_t)s;
            tv_gc_write_barrier_ptr(core->gc, arr, (void*)s);
        } else {
            const uint8_t* seg_start = str->data;
            const uint8_t* end = str->data + str->len;
            uint64_t si = 0;
            uint8_t c0 = ddata[0];
            if (dlen == 1) {
                const uint8_t* q = str->data;
                while (q < end && (q = memchr(q, c0, (size_t)(end - q))) != NULL) {
                    tv_string* s = tv_string_new_copy(core, seg_start, (size_t)(q - seg_start));
                    if (!s) return -1;
                    elems[si++] = (uintptr_t)s;
                    tv_gc_write_barrier_ptr(core->gc, arr, (void*)s);
                    q++;
                    seg_start = q;
                }
            } else {
                const uint8_t* p = str->data;
                while (str->len >= dlen && p <= end - dlen) {
                    if (*p == c0 && memcmp(p, ddata, dlen) == 0) {
                        tv_string* s = tv_string_new_copy(core, seg_start, (size_t)(p - seg_start));
                        if (!s) return -1;
                        elems[si++] = (uintptr_t)s;
                        tv_gc_write_barrier_ptr(core->gc, arr, (void*)s);
                        p += dlen;
                        seg_start = p;
                    } else {
                        p++;
                    }
                }
            }
            tv_string* s = tv_string_new_copy(core, seg_start, (size_t)(end - seg_start));
            if (!s) return -1;
            elems[si] = (uintptr_t)s;
            tv_gc_write_barrier_ptr(core->gc, arr, (void*)s);
        }
        return 0;
    }

    case STR_SUB_REPEAT: {
        int64_t count = get_int_arg(arg, mode);
        if (count <= 0 || str->len == 0) {
            tv_string* res = tv_string_new_copy(core, NULL, 0);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }
        uint64_t n = (uint64_t)count;
        if (str->len > (SIZE_MAX - sizeof(tv_string) - 1) / n) {
            fprintf(stderr, "typev: STR_OP REPEAT result does not fit\n");
            return -1;
        }
        uint64_t new_len = str->len * n;
        size_t total = sizeof(tv_string) + (size_t)new_len + 1;
        tv_string* res = (tv_string*)tv_gc_alloc(core->gc, total, TV_OBJ_STRING);
        if (!res) return -1;
        res->len = new_len;
        res->char_count = str->char_count * n;
        res->data = (uint8_t*)(res + 1);
        for (int64_t i = 0; i < count; i++) {
            memcpy(res->data + i * str->len, str->data, str->len);
        }
        res->data[new_len] = '\0';
        R[dest].ptr = (uintptr_t)tv_str_intern_finish(core->gc, res);
        return 0;
    }

    case STR_SUB_COMPARE_TO: {
        const uint8_t* odata;
        uint64_t olen;
        get_str_arg(arg, mode, &odata, &olen);
        R[dest].i64 = tv_str_compare_bytes(str, odata, olen);
        return 0;
    }

    case STR_SUB_COUNT: {
        const uint8_t* ndata;
        uint64_t nlen;
        get_str_arg(arg, mode, &ndata, &nlen);
        int64_t count = 0;
        if (nlen > 0 && nlen <= str->len) {
            const uint8_t* p = str->data;
            const uint8_t* end = str->data + str->len;
            while (p <= end - nlen) {
                if (memcmp(p, ndata, nlen) == 0) {
                    count++;
                    p += nlen;
                } else {
                    p++;
                }
            }
        }
        R[dest].i64 = count;
        return 0;
    }

    case STR_SUB_REMOVE: {
        const uint8_t* ndata;
        uint64_t nlen;
        get_str_arg(arg, mode, &ndata, &nlen);
        const void* found = tv_memmem(str->data, str->len, ndata, nlen);
        if (!found || nlen == 0) {
            tv_string* res = tv_string_new_copy(core, str->data, (size_t)str->len);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
        } else {
            uint64_t off = (uint64_t)((const uint8_t*)found - str->data);
            uint64_t new_len = str->len - nlen;
            size_t total = sizeof(tv_string) + (size_t)new_len + 1;
            tv_string* res = (tv_string*)tv_gc_alloc(core->gc, total, TV_OBJ_STRING);
            if (!res) return -1;
            res->len = new_len;
            res->data = (uint8_t*)(res + 1);
            memcpy(res->data, str->data, off);
            memcpy(res->data + off, str->data + off + nlen, str->len - off - nlen);
            res->data[new_len] = '\0';
            res->char_count = tv_utf8_codepoint_count(res->data, new_len);
            R[dest].ptr = (uintptr_t)tv_str_intern_finish(core->gc, res);
        }
        return 0;
    }

    case STR_SUB_SUBSTR: {
        int64_t start = get_int_arg(arg, mode);
        if (start < 0) start = 0;
        if ((uint64_t)start >= str->char_count) {
            tv_string* res = tv_string_new_copy(core, NULL, 0);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }
        uint64_t byte_off;
        if (str->len == str->char_count) {
            byte_off = (uint64_t)start;
        } else {
            int64_t off = tv_utf8_cp_to_byte(str->data, str->len, start);
            byte_off = (off >= 0) ? (uint64_t)off : str->len;
        }
        tv_string* res = tv_string_new_copy(core, str->data + byte_off,
                                            (size_t)(str->len - byte_off));
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_TRUNCATE: {
        int64_t maxcp = get_int_arg(arg, mode);
        if (maxcp < 0) maxcp = 0;
        if ((uint64_t)maxcp >= str->char_count) {
            tv_string* res = tv_string_new_copy(core, str->data, (size_t)str->len);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }
        uint64_t byte_len;
        if (str->len == str->char_count) {
            byte_len = (uint64_t)maxcp;
        } else {
            int64_t off = tv_utf8_cp_to_byte(str->data, str->len, maxcp);
            byte_len = (off >= 0) ? (uint64_t)off : str->len;
        }
        tv_string* res = tv_string_new_copy(core, str->data, (size_t)byte_len);
        if (!res) return -1;
        R[dest].ptr = (uintptr_t)res;
        return 0;
    }

    case STR_SUB_PAD_START: {
        int64_t target_len = get_int_arg(arg, mode);
        if (target_len <= 0 || (uint64_t)target_len <= str->char_count) {
            tv_string* res = tv_string_new_copy(core, str->data, (size_t)str->len);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }
        uint64_t pad_count = (uint64_t)target_len - str->char_count;
        uint64_t new_len = pad_count + str->len;
        size_t total = sizeof(tv_string) + (size_t)new_len + 1;
        tv_string* res = (tv_string*)tv_gc_alloc(core->gc, total, TV_OBJ_STRING);
        if (!res) return -1;
        res->len = new_len;
        res->char_count = (uint64_t)target_len;
        res->data = (uint8_t*)(res + 1);
        memset(res->data, ' ', pad_count);
        memcpy(res->data + pad_count, str->data, str->len);
        res->data[new_len] = '\0';
        R[dest].ptr = (uintptr_t)tv_str_intern_finish(core->gc, res);
        return 0;
    }

    case STR_SUB_PAD_END: {
        int64_t target_len = get_int_arg(arg, mode);
        if (target_len <= 0 || (uint64_t)target_len <= str->char_count) {
            tv_string* res = tv_string_new_copy(core, str->data, (size_t)str->len);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }
        uint64_t pad_count = (uint64_t)target_len - str->char_count;
        uint64_t new_len = str->len + pad_count;
        size_t total = sizeof(tv_string) + (size_t)new_len + 1;
        tv_string* res = (tv_string*)tv_gc_alloc(core->gc, total, TV_OBJ_STRING);
        if (!res) return -1;
        res->len = new_len;
        res->char_count = (uint64_t)target_len;
        res->data = (uint8_t*)(res + 1);
        memcpy(res->data, str->data, str->len);
        memset(res->data + str->len, ' ', pad_count);
        res->data[new_len] = '\0';
        R[dest].ptr = (uintptr_t)tv_str_intern_finish(core->gc, res);
        return 0;
    }

    case STR_SUB_JOIN: {
        if (mode != 1) {
            fprintf(stderr, "typev: STR_OP JOIN only supports R mode\n");
            return -1;
        }
        tv_array* arr = (tv_array*)arg.ptr;
        if (TV_UNLIKELY(arr && !tv_array_is_ptr_array(arr))) {
            fprintf(stderr, "typev: STR_OP JOIN needs an array of pointers\n");
            return -1;
        }
        if (!arr || arr->len == 0) {
            tv_string* res = tv_string_new_copy(core, NULL, 0);
            if (!res) return -1;
            R[dest].ptr = (uintptr_t)res;
            return 0;
        }

        uintptr_t* elems = (uintptr_t*)arr->data;

        /* The null pass runs alone and first: the type test dereferences the
           element, so it is safe only once nothing is null. */
        uintptr_t any_null = 0;
        for (uint64_t i = 0; i < arr->len; i++) any_null |= (uintptr_t)(elems[i] == 0);
        if (TV_UNLIKELY(any_null)) { tv_set_null_deref_error(core, NULL); return -1; }

        uint32_t not_string = 0;
        uint64_t total_len = 0;
        uint64_t total_chars = 0;
        for (uint64_t i = 0; i < arr->len; i++) {
            tv_string* s = (tv_string*)elems[i];
            not_string |= (uint32_t)(((tv_obj_header*)s)->type != TV_OBJ_STRING);
            total_len += s->len;
            total_chars += s->char_count;
            if (i > 0) {
                total_len += str->len;
                total_chars += str->char_count;
            }
        }
        if (TV_UNLIKELY(not_string)) {
            fprintf(stderr, "typev: STR_OP JOIN element is not a string\n");
            return -1;
        }

        size_t alloc_total = sizeof(tv_string) + (size_t)total_len + 1;
        tv_string* res = (tv_string*)tv_gc_alloc(core->gc, alloc_total, TV_OBJ_STRING);
        if (!res) return -1;
        res->len = total_len;
        res->char_count = total_chars;
        res->data = (uint8_t*)(res + 1);

        uint64_t pos = 0;
        for (uint64_t i = 0; i < arr->len; i++) {
            if (i > 0 && str->len > 0) {
                memcpy(res->data + pos, str->data, str->len);
                pos += str->len;
            }
            tv_string* s = (tv_string*)elems[i];
            memcpy(res->data + pos, s->data, s->len);
            pos += s->len;
        }
        res->data[total_len] = '\0';

        R[dest].ptr = (uintptr_t)tv_str_intern_finish(core->gc, res);
        return 0;
    }

    default:
        fprintf(stderr, "typev: STR_OP unknown binary sub-op %u (mode %u)\n", sub, mode);
        return -1;
    }
}
