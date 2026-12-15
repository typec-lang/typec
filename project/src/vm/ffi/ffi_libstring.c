#define _GNU_SOURCE

#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "../tv_utf8.h"
#include "../tv_memmem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#if !defined(_WIN32)
#include <regex.h>
#endif


static tv_array* alloc_ptr_array(tv_core* core, uint64_t count) {
    size_t data_size = count * sizeof(uintptr_t);
    size_t total = sizeof(tv_array) + data_size;
    tv_array* arr = (tv_array*)tvffi_host->gc_calloc_nogc(core->gc, total, TV_OBJ_ARRAY_PTR);
    if (!arr) return NULL;
    arr->len = count;
    arr->cap = count;
    arr->isptr = 1;
    arr->esize = sizeof(uintptr_t);
    arr->data = (uint8_t*)(arr + 1);
    return arr;
}

static tv_array* alloc_scalar_array(tv_core* core, uint64_t count, uint8_t esize) {
    size_t data_size = count * esize;
    size_t total = sizeof(tv_array) + data_size;
    tv_array* arr = (tv_array*)tvffi_host->gc_calloc_nogc(core->gc, total, TV_OBJ_ARRAY);
    if (!arr) return NULL;
    arr->len = count;
    arr->cap = count;
    arr->esize = esize;
    arr->data = (uint8_t*)(arr + 1);
    return arr;
}

static const char* find_substr(const char* haystack, size_t haystack_len,
                                const char* needle, size_t needle_len,
                                size_t offset) {
    if (offset > haystack_len) return NULL;
    if (needle_len == 0) return haystack + offset;
    if (needle_len > haystack_len - offset) return NULL;

    for (size_t i = offset; i <= haystack_len - needle_len; i++) {
        if (memcmp(haystack + i, needle, needle_len) == 0) {
            return haystack + i;
        }
    }
    return NULL;
}

static const char* rfind_substr(const char* haystack, size_t haystack_len,
                                 const char* needle, size_t needle_len,
                                 size_t offset) {
    if (needle_len == 0) return haystack + (offset < haystack_len ? offset : haystack_len);
    if (needle_len > haystack_len) return NULL;

    size_t start = offset;
    if (start > haystack_len - needle_len) {
        start = haystack_len - needle_len;
    }

    for (size_t i = start + 1; i > 0; i--) {
        if (memcmp(haystack + (i - 1), needle, needle_len) == 0) {
            return haystack + (i - 1);
        }
    }
    return NULL;
}

static int char_in_set(char c, const char* set, size_t set_len) {
    for (size_t i = 0; i < set_len; i++) {
        if (c == set[i]) return 1;
    }
    return 0;
}

static uint32_t utf8_decode(const uint8_t** pp, const uint8_t* end) {
    const uint8_t* p = *pp;
    if (p >= end) return 0xFFFD;

    uint8_t b0 = *p;
    if (b0 < 0x80) {
        *pp = p + 1;
        return b0;
    } else if ((b0 & 0xE0) == 0xC0) {
        if (p + 1 >= end) { *pp = end; return 0xFFFD; }
        uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (p[1] & 0x3F);
        *pp = p + 2;
        return cp;
    } else if ((b0 & 0xF0) == 0xE0) {
        if (p + 2 >= end) { *pp = end; return 0xFFFD; }
        uint32_t cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        *pp = p + 3;
        return cp;
    } else if ((b0 & 0xF8) == 0xF0) {
        if (p + 3 >= end) { *pp = end; return 0xFFFD; }
        uint32_t cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12)
                    | ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        *pp = p + 4;
        return cp;
    } else {
        *pp = p + 1;
        return 0xFFFD;
    }
}

static size_t utf8_count_codepoints(const uint8_t* data, size_t len) {
    const uint8_t* p = data;
    const uint8_t* end = data + len;
    size_t count = 0;
    while (p < end) {
        utf8_decode(&p, end);
        count++;
    }
    return count;
}

static size_t str_cp_to_byte_off(const tv_string* s, uint64_t cp) {
    if (s->len == s->char_count) return cp;
    if (cp >= s->char_count) return (size_t)s->len;
    int64_t off = tv_utf8_cp_to_byte(s->data, s->len, (int64_t)cp);
    return off < 0 ? (size_t)s->len : (size_t)off;
}


static const char b64_encode_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static const uint8_t b64_decode_table[256] = {
    ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
    ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,
    ['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,['W']=22,['X']=23,
    ['Y']=24,['Z']=25,['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,
    ['g']=32,['h']=33,['i']=34,['j']=35,['k']=36,['l']=37,['m']=38,['n']=39,
    ['o']=40,['p']=41,['q']=42,['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,
    ['w']=48,['x']=49,['y']=50,['z']=51,['0']=52,['1']=53,['2']=54,['3']=55,
    ['4']=56,['5']=57,['6']=58,['7']=59,['8']=60,['9']=61,['+']=62,['/']=63,
};

static inline void ffi_return_string(tv_core* core, tv_reg* args, const char* buf, size_t len) {
    tv_string* str = tvffi_string_new(core, buf, len);
    TV_FFI_SET_PTR(core, args, 0, str);
}

/* For bytes that were decoded, not sliced from a string: they may not be UTF-8. */
static inline void ffi_return_string_lossy(tv_core* core, tv_reg* args, const char* buf, size_t len) {
    tv_string* str = tvffi_string_new_lossy(core, buf, len);
    TV_FFI_SET_PTR(core, args, 0, str);
}

static void ffi_str_substring(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    uint64_t start = args[1].u64;
    uint64_t end = args[2].u64;

    if (start > s->char_count) start = s->char_count;
    if (end > s->char_count) end = s->char_count;
    if (start > end) { uint64_t t = start; start = end; end = t; }

    size_t bstart = str_cp_to_byte_off(s, start);
    size_t bend = str_cp_to_byte_off(s, end);
    ffi_return_string(core, args, (const char*)s->data + bstart, bend - bstart);
}

static void ffi_str_slice2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    int64_t start = args[1].i64;
    int64_t end = args[2].i64;

    int64_t clen = (int64_t)s->char_count;
    if (start < 0) start += clen;
    if (end < 0) end += clen;
    if (start < 0) start = 0;
    if (end < 0) end = 0;
    if (start > clen) start = clen;
    if (end > clen) end = clen;

    if (start >= end) {
        ffi_return_string(core, args, "", 0);
    } else {
        size_t bstart = str_cp_to_byte_off(s, (uint64_t)start);
        size_t bend = str_cp_to_byte_off(s, (uint64_t)end);
        ffi_return_string(core, args, (const char*)s->data + bstart, bend - bstart);
    }
}

static void ffi_str_slice1(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    int64_t start = args[1].i64;

    int64_t clen = (int64_t)s->char_count;
    if (start < 0) start += clen;
    if (start < 0) start = 0;
    if (start >= clen) {
        ffi_return_string(core, args, "", 0);
    } else {
        size_t bstart = str_cp_to_byte_off(s, (uint64_t)start);
        ffi_return_string(core, args, (const char*)s->data + bstart, (size_t)(s->len - bstart));
    }
}

static void ffi_str_substr2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    uint64_t start = args[1].u64;
    uint64_t length = args[2].u64;

    if (start >= s->char_count) {
        ffi_return_string(core, args, "", 0);
        return;
    }
    uint64_t end = start + length;
    if (end > s->char_count) end = s->char_count;
    size_t bstart = str_cp_to_byte_off(s, start);
    size_t bend = str_cp_to_byte_off(s, end);
    ffi_return_string(core, args, (const char*)s->data + bstart, bend - bstart);
}

static void ffi_str_nat(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    uint64_t index = args[1].u64;

    if (index == 0 || index > s->char_count) {
        ffi_return_string(core, args, "", 0);
    } else {
        uint64_t fwd = s->char_count - index;
        size_t bstart = str_cp_to_byte_off(s, fwd);
        size_t bnext = str_cp_to_byte_off(s, fwd + 1);
        ffi_return_string(core, args, (const char*)s->data + bstart, bnext - bstart);
    }
}

static void ffi_str_starts_with2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* prefix = (tv_string*)args[1].ptr;
    uint64_t position = args[2].u64;

    if (position > s->char_count) {
        args[0].i64 = 0;
        return;
    }
    size_t bpos = str_cp_to_byte_off(s, position);
    if (prefix->len > s->len - bpos) {
        args[0].i64 = 0;
    } else {
        args[0].i64 = (memcmp(s->data + bpos, prefix->data, prefix->len) == 0) ? 1 : 0;
    }
}

static void ffi_str_ends_with2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* suffix = (tv_string*)args[1].ptr;
    uint64_t length = args[2].u64;

    if (length > s->char_count) length = s->char_count;
    uint64_t blength = str_cp_to_byte_off(s, length);
    if (suffix->len > blength) {
        args[0].i64 = 0;
    } else {
        uint64_t offset = blength - suffix->len;
        args[0].i64 = (memcmp(s->data + offset, suffix->data, suffix->len) == 0) ? 1 : 0;
    }
}

static void ffi_str_contains2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* sub = (tv_string*)args[1].ptr;
    uint64_t position = args[2].u64;

    size_t bpos = (position >= s->char_count) ? (size_t)s->len
                                              : str_cp_to_byte_off(s, position);
    const char* found = find_substr((const char*)s->data, s->len,
                                    (const char*)sub->data, sub->len, bpos);
    args[0].i64 = found ? 1 : 0;
}

static void ffi_str_index_of2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* sub = (tv_string*)args[1].ptr;
    uint64_t position = args[2].u64;

    size_t bpos = (position >= s->char_count) ? (size_t)s->len
                                              : str_cp_to_byte_off(s, position);
    const char* found = find_substr((const char*)s->data, s->len,
                                    (const char*)sub->data, sub->len, bpos);
    if (found) {
        uint64_t byte_off = (uint64_t)(found - (const char*)s->data);
        args[0].u64 = (s->len == s->char_count) ? byte_off
                                                : tv_utf8_byte_to_cp(s->data, byte_off);
    } else {
        args[0].u64 = UINT64_MAX;
    }
}

static void ffi_str_last_index_of2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* sub = (tv_string*)args[1].ptr;
    uint64_t position = args[2].u64;

    size_t bpos = (position >= s->char_count) ? (size_t)s->len
                                              : str_cp_to_byte_off(s, position);
    const char* found = rfind_substr((const char*)s->data, s->len,
                                     (const char*)sub->data, sub->len, bpos);
    if (found) {
        uint64_t byte_off = (uint64_t)(found - (const char*)s->data);
        args[0].u64 = (s->len == s->char_count) ? byte_off
                                                : tv_utf8_byte_to_cp(s->data, byte_off);
    } else {
        args[0].u64 = UINT64_MAX;
    }
}

/* The five regex methods, absent on Windows until an engine is vendored. The
   slots keep real stubs: a NULL fn makes the loader refuse the whole plugin. */
#if defined(_WIN32)
static void regex_absent(const char* name) {
    fprintf(stderr, "typev: std.string.%s needs POSIX regex, which this build "
                    "does not have\n", name);
    abort();
}
static void ffi_str_matches(tv_core* c, tv_reg* a)          { (void)c; (void)a; regex_absent("matches"); }
static void ffi_str_search(tv_core* c, tv_reg* a)           { (void)c; (void)a; regex_absent("search"); }
static void ffi_str_replace_pattern(tv_core* c, tv_reg* a)  { (void)c; (void)a; regex_absent("replace_pattern"); }
static void ffi_str_split_by_pattern(tv_core* c, tv_reg* a) { (void)c; (void)a; regex_absent("split_by_pattern"); }
static void ffi_str_extract_all(tv_core* c, tv_reg* a)      { (void)c; (void)a; regex_absent("extract_all"); }
#else
static void ffi_str_matches(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* pattern = (tv_string*)args[1].ptr;

    const char* subject = tvffi_cstr(core, s);
    const char* pattern_text = tvffi_cstr(core, pattern);
    if (!subject || !pattern_text) return;

    regex_t re;
    if (regcomp(&re, pattern_text, REG_EXTENDED | REG_NOSUB) != 0) {
        args[0].i64 = 0;
        return;
    }
    int result = regexec(&re, subject, 0, NULL, 0);
    regfree(&re);
    args[0].i64 = result == 0 ? 1 : 0;
}

static void ffi_str_search(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* pattern = (tv_string*)args[1].ptr;

    const char* subject = tvffi_cstr(core, s);
    const char* pattern_text = tvffi_cstr(core, pattern);
    if (!subject || !pattern_text) return;

    regex_t re;
    if (regcomp(&re, pattern_text, REG_EXTENDED) != 0) {
        ffi_return_string(core, args, "", 0);
        return;
    }
    regmatch_t match;
    if (regexec(&re, subject, 1, &match, 0) == 0) {
        size_t len = (size_t)(match.rm_eo - match.rm_so);
        ffi_return_string(core, args, (const char*)s->data + match.rm_so, len);
    } else {
        ffi_return_string(core, args, "", 0);
    }
    regfree(&re);
}

static void ffi_str_replace_pattern(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* pattern = (tv_string*)args[1].ptr;
    tv_string* replacement = (tv_string*)args[2].ptr;

    const char* subject = tvffi_cstr(core, s);
    const char* pattern_text = tvffi_cstr(core, pattern);
    if (!subject || !pattern_text) return;

    regex_t re;
    if (regcomp(&re, pattern_text, REG_EXTENDED) != 0) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    size_t cap = s->len + replacement->len * 4 + 1;
    char* result = malloc(cap);
    if (TV_UNLIKELY(!result)) {
        regfree(&re);
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t rlen = 0;
    const char* src = (const char*)s->data;
    size_t src_len = s->len;
    size_t offset = 0;
    regmatch_t match;

    while (offset <= src_len && regexec(&re, src + offset, 1, &match, offset > 0 ? REG_NOTBOL : 0) == 0) {
        size_t match_start = offset + (size_t)match.rm_so;
        size_t match_end = offset + (size_t)match.rm_eo;

        size_t before_len = match_start - offset;
        if (rlen + before_len + replacement->len >= cap) {
            cap = (rlen + before_len + replacement->len) * 2 + 1;
            char* grown = realloc(result, cap);
            if (TV_UNLIKELY(!grown)) {
                free(result);
                regfree(&re);
                ffi_return_string(core, args, (const char*)s->data, s->len);
                return;
            }
            result = grown;
        }
        memcpy(result + rlen, src + offset, before_len);
        rlen += before_len;
        memcpy(result + rlen, replacement->data, replacement->len);
        rlen += replacement->len;

        if (match_end == match_start) {
            if (match_end >= src_len) {
                offset = match_end;
                break;
            }
            if (rlen + 1 >= cap) {
                cap *= 2;
                char* grown = realloc(result, cap);
                if (TV_UNLIKELY(!grown)) {
                    free(result);
                    regfree(&re);
                    ffi_return_string(core, args, (const char*)s->data, s->len);
                    return;
                }
                result = grown;
            }
            result[rlen++] = src[match_end];
            offset = match_end + 1;
        } else {
            offset = match_end;
        }
    }

    size_t remaining = offset < src_len ? src_len - offset : 0;
    if (rlen + remaining >= cap) {
        cap = rlen + remaining + 1;
        char* grown = realloc(result, cap);
        if (TV_UNLIKELY(!grown)) {
            free(result);
            regfree(&re);
            ffi_return_string(core, args, (const char*)s->data, s->len);
            return;
        }
        result = grown;
    }
    memcpy(result + rlen, src + offset, remaining);
    rlen += remaining;

    ffi_return_string(core, args, result, rlen);
    free(result);
    regfree(&re);
}

static void ffi_str_split_by_pattern(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* pattern = (tv_string*)args[1].ptr;

    const char* subject = tvffi_cstr(core, s);
    const char* pattern_text = tvffi_cstr(core, pattern);
    if (!subject || !pattern_text) return;

    regex_t re;
    if (regcomp(&re, pattern_text, REG_EXTENDED) != 0) {
        tv_array* arr = alloc_ptr_array(core, 1);
        if (arr) {
            tv_string* elem = tvffi_string_new(core, s->data, s->len);
            ((uintptr_t*)arr->data)[0] = (uintptr_t)elem;
        }
        TV_FFI_SET_PTR(core, args, 0, arr);
        return;
    }

    size_t count = 0;
    size_t offset = 0;
    regmatch_t match;
    const char* src = (const char*)s->data;
    size_t src_len = s->len;

    while (offset <= src_len && regexec(&re, src + offset, 1, &match, offset > 0 ? REG_NOTBOL : 0) == 0) {
        count++;
        size_t match_end = offset + (size_t)match.rm_eo;
        if (match_end == offset + (size_t)match.rm_so) {
            if (match_end >= src_len) { offset = match_end; break; }
            offset = match_end + 1;
        } else {
            offset = match_end;
        }
    }
    count++;

    tv_array* arr = alloc_ptr_array(core, count);
    if (!arr) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        regfree(&re);
        return;
    }

    offset = 0;
    size_t idx = 0;
    while (offset <= src_len && regexec(&re, src + offset, 1, &match, offset > 0 ? REG_NOTBOL : 0) == 0) {
        size_t seg_start = offset;
        size_t seg_end = offset + (size_t)match.rm_so;
        tv_string* elem = tvffi_string_new(core, src + seg_start, seg_end - seg_start);
        ((uintptr_t*)arr->data)[idx++] = (uintptr_t)elem;

        size_t match_end = offset + (size_t)match.rm_eo;
        if (match_end == offset + (size_t)match.rm_so) {
            if (match_end >= src_len) { offset = match_end; break; }
            offset = match_end + 1;
        } else {
            offset = match_end;
        }
    }
    tv_string* elem = tvffi_string_new(core, src + offset,
                                       offset < src_len ? src_len - offset : 0);
    ((uintptr_t*)arr->data)[idx] = (uintptr_t)elem;

    TV_FFI_SET_PTR(core, args, 0, arr);
    regfree(&re);
}

static void ffi_str_extract_all(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* pattern = (tv_string*)args[1].ptr;

    const char* subject = tvffi_cstr(core, s);
    const char* pattern_text = tvffi_cstr(core, pattern);
    if (!subject || !pattern_text) return;

    regex_t re;
    if (regcomp(&re, pattern_text, REG_EXTENDED) != 0) {
        tv_array* arr = alloc_ptr_array(core, 0);
        TV_FFI_SET_PTR(core, args, 0, arr);
        return;
    }

    size_t count = 0;
    size_t offset = 0;
    regmatch_t match;
    const char* src = (const char*)s->data;
    size_t src_len = s->len;

    while (offset <= src_len && regexec(&re, src + offset, 1, &match, offset > 0 ? REG_NOTBOL : 0) == 0) {
        count++;
        size_t match_end = offset + (size_t)match.rm_eo;
        if (match_end == offset + (size_t)match.rm_so) {
            if (match_end >= src_len) { offset = match_end; break; }
            offset = match_end + 1;
        } else {
            offset = match_end;
        }
    }

    tv_array* arr = alloc_ptr_array(core, count);
    if (!arr) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        regfree(&re);
        return;
    }

    offset = 0;
    size_t idx = 0;
    while (offset <= src_len && regexec(&re, src + offset, 1, &match, offset > 0 ? REG_NOTBOL : 0) == 0) {
        size_t mstart = offset + (size_t)match.rm_so;
        size_t mlen = (size_t)(match.rm_eo - match.rm_so);
        tv_string* elem = tvffi_string_new(core, src + mstart, mlen);
        ((uintptr_t*)arr->data)[idx++] = (uintptr_t)elem;

        size_t match_end = offset + (size_t)match.rm_eo;
        if (match_end == offset + (size_t)match.rm_so) {
            if (match_end >= src_len) { offset = match_end; break; }
            offset = match_end + 1;
        } else {
            offset = match_end;
        }
    }

    TV_FFI_SET_PTR(core, args, 0, arr);
    regfree(&re);
}
#endif /* _WIN32 */

static void ffi_str_replace_first(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* old_s = (tv_string*)args[1].ptr;
    tv_string* new_s = (tv_string*)args[2].ptr;

    const char* found = find_substr((const char*)s->data, s->len,
                                    (const char*)old_s->data, old_s->len, 0);
    if (!found) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    size_t pos = (size_t)(found - (const char*)s->data);
    size_t result_len = s->len - old_s->len + new_s->len;
    char* result = malloc(result_len + 1);
    if (TV_UNLIKELY(!result)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    memcpy(result, s->data, pos);
    memcpy(result + pos, new_s->data, new_s->len);
    memcpy(result + pos + new_s->len, s->data + pos + old_s->len, s->len - pos - old_s->len);

    ffi_return_string(core, args, result, result_len);
    free(result);
}

static void ffi_str_replace_last(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* old_s = (tv_string*)args[1].ptr;
    tv_string* new_s = (tv_string*)args[2].ptr;

    const char* found = rfind_substr((const char*)s->data, s->len,
                                     (const char*)old_s->data, old_s->len, s->len);
    if (!found) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    size_t pos = (size_t)(found - (const char*)s->data);
    size_t result_len = s->len - old_s->len + new_s->len;
    char* result = malloc(result_len + 1);
    if (TV_UNLIKELY(!result)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    memcpy(result, s->data, pos);
    memcpy(result + pos, new_s->data, new_s->len);
    memcpy(result + pos + new_s->len, s->data + pos + old_s->len, s->len - pos - old_s->len);

    ffi_return_string(core, args, result, result_len);
    free(result);
}

static void ffi_str_replace_all(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* old_s = (tv_string*)args[1].ptr;
    tv_string* new_s = (tv_string*)args[2].ptr;

    if (old_s->len == 0) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    size_t count = 0;
    size_t offset = 0;
    while (offset <= s->len) {
        const char* found = find_substr((const char*)s->data, s->len,
                                        (const char*)old_s->data, old_s->len, offset);
        if (!found) break;
        count++;
        offset = (size_t)(found - (const char*)s->data) + old_s->len;
    }

    if (count == 0) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    size_t result_len;
    if (new_s->len >= old_s->len) {
        result_len = s->len + count * (new_s->len - old_s->len);
    } else {
        result_len = s->len - count * (old_s->len - new_s->len);
    }
    char* result = malloc(result_len + 1);
    if (TV_UNLIKELY(!result)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t rpos = 0;
    offset = 0;

    while (offset <= s->len) {
        const char* found = find_substr((const char*)s->data, s->len,
                                        (const char*)old_s->data, old_s->len, offset);
        if (!found) break;
        size_t pos = (size_t)(found - (const char*)s->data);
        memcpy(result + rpos, s->data + offset, pos - offset);
        rpos += pos - offset;
        memcpy(result + rpos, new_s->data, new_s->len);
        rpos += new_s->len;
        offset = pos + old_s->len;
    }
    memcpy(result + rpos, s->data + offset, s->len - offset);
    rpos += s->len - offset;

    ffi_return_string(core, args, result, rpos);
    free(result);
}

static void ffi_str_trim_chars(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* chars = (tv_string*)args[1].ptr;

    size_t start = 0;
    while (start < s->len && char_in_set((char)s->data[start], (const char*)chars->data, chars->len))
        start++;
    size_t end = s->len;
    while (end > start && char_in_set((char)s->data[end - 1], (const char*)chars->data, chars->len))
        end--;
    ffi_return_string(core, args, (const char*)s->data + start, end - start);
}

static void ffi_str_trim_start_chars(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* chars = (tv_string*)args[1].ptr;

    size_t start = 0;
    while (start < s->len && char_in_set((char)s->data[start], (const char*)chars->data, chars->len))
        start++;
    ffi_return_string(core, args, (const char*)s->data + start, s->len - start);
}

static void ffi_str_trim_end_chars(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* chars = (tv_string*)args[1].ptr;

    size_t end = s->len;
    while (end > 0 && char_in_set((char)s->data[end - 1], (const char*)chars->data, chars->len))
        end--;
    ffi_return_string(core, args, (const char*)s->data, end);
}

static void ffi_str_split2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* sep = (tv_string*)args[1].ptr;
    uint64_t limit = args[2].u64;

    if (sep->len == 0 || limit == 0) {
        tv_array* arr = alloc_ptr_array(core, 1);
        if (arr) {
            tv_string* elem = tvffi_string_new(core, s->data, s->len);
            ((uintptr_t*)arr->data)[0] = (uintptr_t)elem;
        }
        TV_FFI_SET_PTR(core, args, 0, arr);
        return;
    }

    size_t count = 0;
    size_t offset = 0;
    while (count < limit - 1 && offset <= s->len) {
        const char* found = find_substr((const char*)s->data, s->len,
                                        (const char*)sep->data, sep->len, offset);
        if (!found) break;
        count++;
        offset = (size_t)(found - (const char*)s->data) + sep->len;
    }
    count++;

    tv_array* arr = alloc_ptr_array(core, count);
    if (!arr) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        return;
    }

    offset = 0;
    size_t idx = 0;
    while (idx < count - 1) {
        const char* found = find_substr((const char*)s->data, s->len,
                                        (const char*)sep->data, sep->len, offset);
        if (!found) break;
        size_t pos = (size_t)(found - (const char*)s->data);
        tv_string* elem = tvffi_string_new(core, s->data + offset, pos - offset);
        ((uintptr_t*)arr->data)[idx++] = (uintptr_t)elem;
        offset = pos + sep->len;
    }
    tv_string* elem = tvffi_string_new(core, s->data + offset, s->len - offset);
    ((uintptr_t*)arr->data)[idx] = (uintptr_t)elem;

    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_str_split_by_lines(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    size_t count = 1;
    for (size_t i = 0; i < s->len; i++) {
        if (s->data[i] == '\n') count++;
        else if (s->data[i] == '\r') {
            count++;
            if (i + 1 < s->len && s->data[i + 1] == '\n') i++;
        }
    }

    tv_array* arr = alloc_ptr_array(core, count);
    if (!arr) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        return;
    }

    size_t idx = 0;
    size_t start = 0;
    for (size_t i = 0; i < s->len; i++) {
        if (s->data[i] == '\n') {
            tv_string* elem = tvffi_string_new(core, s->data + start, i - start);
            ((uintptr_t*)arr->data)[idx++] = (uintptr_t)elem;
            start = i + 1;
        } else if (s->data[i] == '\r') {
            tv_string* elem = tvffi_string_new(core, s->data + start, i - start);
            ((uintptr_t*)arr->data)[idx++] = (uintptr_t)elem;
            if (i + 1 < s->len && s->data[i + 1] == '\n') i++;
            start = i + 1;
        }
    }
    tv_string* elem = tvffi_string_new(core, s->data + start, s->len - start);
    ((uintptr_t*)arr->data)[idx] = (uintptr_t)elem;

    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_str_split_by_chars(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    size_t count = utf8_count_codepoints(s->data, s->len);

    tv_array* arr = alloc_ptr_array(core, count);
    if (!arr) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        return;
    }

    const uint8_t* p = s->data;
    const uint8_t* end = s->data + s->len;
    size_t idx = 0;
    while (p < end) {
        const uint8_t* char_start = p;
        utf8_decode(&p, end);
        size_t char_len = (size_t)(p - char_start);
        tv_string* elem = tvffi_string_new(core, char_start, char_len);
        ((uintptr_t*)arr->data)[idx++] = (uintptr_t)elem;
    }

    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_str_split_by_bytes(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    tv_array* arr = tvffi_bytes_new(core, s->data, s->len);
    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_str_equals(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* other = (tv_string*)args[1].ptr;

    args[0].i64 = (s->len == other->len && memcmp(s->data, other->data, s->len) == 0) ? 1 : 0;
}

static void ffi_str_equals_ignore_case(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* other = (tv_string*)args[1].ptr;

    if (s->len != other->len) {
        args[0].i64 = 0;
        return;
    }
    for (size_t i = 0; i < s->len; i++) {
        if (tolower(s->data[i]) != tolower(other->data[i])) {
            args[0].i64 = 0;
            return;
        }
    }
    args[0].i64 = 1;
}

static void ffi_str_compare_to_ignore_case(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* other = (tv_string*)args[1].ptr;

    size_t min_len = s->len < other->len ? s->len : other->len;
    for (size_t i = 0; i < min_len; i++) {
        int a = tolower(s->data[i]);
        int b = tolower(other->data[i]);
        if (a != b) {
            args[0].i64 = (int64_t)(a - b);
            return;
        }
    }
    args[0].i64 = (int64_t)s->len - (int64_t)other->len;
}

static void ffi_str_to_base64(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    size_t out_len = ((s->len + 2) / 3) * 4;
    char* out = malloc(out_len + 1);
    if (TV_UNLIKELY(!out)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t oi = 0;

    for (size_t i = 0; i < s->len; i += 3) {
        uint32_t n = (uint32_t)s->data[i] << 16;
        if (i + 1 < s->len) n |= (uint32_t)s->data[i + 1] << 8;
        if (i + 2 < s->len) n |= (uint32_t)s->data[i + 2];

        out[oi++] = b64_encode_table[(n >> 18) & 0x3F];
        out[oi++] = b64_encode_table[(n >> 12) & 0x3F];
        out[oi++] = (i + 1 < s->len) ? b64_encode_table[(n >> 6) & 0x3F] : '=';
        out[oi++] = (i + 2 < s->len) ? b64_encode_table[n & 0x3F] : '=';
    }

    ffi_return_string(core, args, out, oi);
    free(out);
}

static void ffi_str_from_base64(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    if (s->len == 0) {
        ffi_return_string(core, args, "", 0);
        return;
    }

    size_t out_cap = (s->len / 4) * 3 + 3;
    char* out = malloc(out_cap);
    if (TV_UNLIKELY(!out)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t oi = 0;

    for (size_t i = 0; i < s->len; ) {
        while (i < s->len && (s->data[i] == ' ' || s->data[i] == '\n' || s->data[i] == '\r' || s->data[i] == '\t'))
            i++;
        if (i >= s->len) break;

        uint32_t sextet[4] = {0, 0, 0, 0};
        int pad = 0;
        for (int j = 0; j < 4 && i < s->len; j++, i++) {
            while (i < s->len && (s->data[i] == ' ' || s->data[i] == '\n' || s->data[i] == '\r' || s->data[i] == '\t'))
                i++;
            if (i >= s->len) break;
            if (s->data[i] == '=') {
                pad++;
                sextet[j] = 0;
            } else {
                sextet[j] = b64_decode_table[s->data[i]];
            }
        }

        uint32_t n = (sextet[0] << 18) | (sextet[1] << 12) | (sextet[2] << 6) | sextet[3];
        if (oi + 3 > out_cap) {
            out_cap *= 2;
            char* grown = realloc(out, out_cap);
            if (TV_UNLIKELY(!grown)) {
                free(out);
                ffi_return_string(core, args, (const char*)s->data, s->len);
                return;
            }
            out = grown;
        }
        out[oi++] = (char)((n >> 16) & 0xFF);
        if (pad < 2) out[oi++] = (char)((n >> 8) & 0xFF);
        if (pad < 1) out[oi++] = (char)(n & 0xFF);
    }

    ffi_return_string_lossy(core, args, out, oi);
    free(out);
}

static void ffi_str_url_encode(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    size_t cap = s->len * 3 + 1;
    char* out = malloc(cap);
    if (TV_UNLIKELY(!out)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t oi = 0;

    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out[oi++] = (char)c;
        } else {
            out[oi++] = '%';
            out[oi++] = hex[c >> 4];
            out[oi++] = hex[c & 0x0F];
        }
    }

    ffi_return_string(core, args, out, oi);
    free(out);
}

static int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static void ffi_str_url_decode(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    char* out = malloc(s->len + 1);
    if (TV_UNLIKELY(!out)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t oi = 0;

    for (size_t i = 0; i < s->len; i++) {
        if (s->data[i] == '%' && i + 2 < s->len) {
            int h = hex_val(s->data[i + 1]);
            int l = hex_val(s->data[i + 2]);
            if (h >= 0 && l >= 0) {
                out[oi++] = (char)((h << 4) | l);
                i += 2;
                continue;
            }
        }
        if (s->data[i] == '+') {
            out[oi++] = ' ';
        } else {
            out[oi++] = (char)s->data[i];
        }
    }

    ffi_return_string_lossy(core, args, out, oi);
    free(out);
}

static void ffi_str_html_encode(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    size_t cap = s->len * 6 + 1;
    char* out = malloc(cap);
    if (TV_UNLIKELY(!out)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t oi = 0;

    for (size_t i = 0; i < s->len; i++) {
        switch (s->data[i]) {
            case '&':  memcpy(out + oi, "&amp;", 5);  oi += 5; break;
            case '<':  memcpy(out + oi, "&lt;", 4);    oi += 4; break;
            case '>':  memcpy(out + oi, "&gt;", 4);    oi += 4; break;
            case '"':  memcpy(out + oi, "&quot;", 6);  oi += 6; break;
            case '\'': memcpy(out + oi, "&#39;", 5);   oi += 5; break;
            default:   out[oi++] = (char)s->data[i]; break;
        }
    }

    ffi_return_string(core, args, out, oi);
    free(out);
}

static void ffi_str_html_decode(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    char* out = malloc(s->len + 1);
    if (TV_UNLIKELY(!out)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t oi = 0;
    const char* src = (const char*)s->data;
    size_t len = s->len;

    for (size_t i = 0; i < len; i++) {
        if (src[i] == '&') {
            if (i + 3 < len && strncmp(src + i, "&lt;", 4) == 0) {
                out[oi++] = '<'; i += 3;
            } else if (i + 3 < len && strncmp(src + i, "&gt;", 4) == 0) {
                out[oi++] = '>'; i += 3;
            } else if (i + 4 < len && strncmp(src + i, "&amp;", 5) == 0) {
                out[oi++] = '&'; i += 4;
            } else if (i + 5 < len && strncmp(src + i, "&quot;", 6) == 0) {
                out[oi++] = '"'; i += 5;
            } else if (i + 4 < len && strncmp(src + i, "&#39;", 5) == 0) {
                out[oi++] = '\''; i += 4;
            } else {
                out[oi++] = '&';
            }
        } else {
            out[oi++] = src[i];
        }
    }

    ffi_return_string_lossy(core, args, out, oi);
    free(out);
}

static uint8_t* put_u16le(uint8_t* out, uint16_t v) {
    out[0] = (uint8_t)(v & 0xFF);
    out[1] = (uint8_t)(v >> 8);
    return out + 2;
}

static void ffi_str_to_utf16(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    const uint8_t* p = s->data;
    const uint8_t* end = s->data + s->len;
    size_t u16_count = 0;
    while (p < end) {
        uint32_t cp = utf8_decode(&p, end);
        u16_count += (cp >= 0x10000) ? 2 : 1;
    }

    tv_array* arr = alloc_scalar_array(core, u16_count * 2, 1);
    if (!arr) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        return;
    }

    uint8_t* out = arr->data;
    p = s->data;
    while (p < end) {
        uint32_t cp = utf8_decode(&p, end);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out = put_u16le(out, (uint16_t)(0xD800 | (cp >> 10)));
            out = put_u16le(out, (uint16_t)(0xDC00 | (cp & 0x3FF)));
        } else {
            out = put_u16le(out, (uint16_t)cp);
        }
    }

    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_str_to_utf32(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    size_t count = utf8_count_codepoints(s->data, s->len);

    tv_array* arr = alloc_scalar_array(core, count * 4, 1);
    if (!arr) {
        TV_FFI_SET_PTR(core, args, 0, NULL);
        return;
    }

    uint8_t* out = arr->data;
    const uint8_t* p = s->data;
    const uint8_t* end = s->data + s->len;
    while (p < end) {
        uint32_t cp = utf8_decode(&p, end);
        out = put_u16le(out, (uint16_t)(cp & 0xFFFF));
        out = put_u16le(out, (uint16_t)(cp >> 16));
    }

    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_str_filter(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* allowed = (tv_string*)args[1].ptr;

    char* out = malloc(s->len + 1);
    if (TV_UNLIKELY(!out)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t oi = 0;
    for (size_t i = 0; i < s->len; i++) {
        if (char_in_set((char)s->data[i], (const char*)allowed->data, allowed->len)) {
            out[oi++] = (char)s->data[i];
        }
    }

    ffi_return_string(core, args, out, oi);
    free(out);
}

static void ffi_str_truncate2(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    uint64_t max_length = args[1].u64;
    tv_string* suffix = (tv_string*)args[2].ptr;

    if (s->len <= max_length) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    if (max_length <= suffix->len) {
        ffi_return_string(core, args, (const char*)suffix->data, suffix->len);
        return;
    }

    size_t text_len = (size_t)(max_length - suffix->len);
    size_t result_len = text_len + suffix->len;
    char* result = malloc(result_len + 1);
    if (TV_UNLIKELY(!result)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    memcpy(result, s->data, text_len);
    memcpy(result + text_len, suffix->data, suffix->len);

    ffi_return_string(core, args, result, result_len);
    free(result);
}

static void ffi_str_indent_spaces(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    uint64_t spaces = args[1].u64;

    if (s->len == 0) {
        ffi_return_string(core, args, "", 0);
        return;
    }

    size_t line_count = 1;
    for (size_t i = 0; i < s->len; i++) {
        if (s->data[i] == '\n') line_count++;
    }

    size_t result_cap = s->len + line_count * spaces + 1;
    char* result = malloc(result_cap);
    if (TV_UNLIKELY(!result)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t rpos = 0;

    for (uint64_t j = 0; j < spaces; j++) result[rpos++] = ' ';

    for (size_t i = 0; i < s->len; i++) {
        result[rpos++] = (char)s->data[i];
        if (s->data[i] == '\n' && i + 1 < s->len) {
            for (uint64_t j = 0; j < spaces; j++) result[rpos++] = ' ';
        }
    }

    ffi_return_string(core, args, result, rpos);
    free(result);
}

static void ffi_str_indent_prefix(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;
    tv_string* prefix = (tv_string*)args[1].ptr;

    if (s->len == 0) {
        ffi_return_string(core, args, "", 0);
        return;
    }

    size_t line_count = 1;
    for (size_t i = 0; i < s->len; i++) {
        if (s->data[i] == '\n') line_count++;
    }

    size_t result_cap = s->len + line_count * prefix->len + 1;
    char* result = malloc(result_cap);
    if (TV_UNLIKELY(!result)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t rpos = 0;

    memcpy(result + rpos, prefix->data, prefix->len);
    rpos += prefix->len;

    for (size_t i = 0; i < s->len; i++) {
        result[rpos++] = (char)s->data[i];
        if (s->data[i] == '\n' && i + 1 < s->len) {
            memcpy(result + rpos, prefix->data, prefix->len);
            rpos += prefix->len;
        }
    }

    ffi_return_string(core, args, result, rpos);
    free(result);
}

static void ffi_str_dedent(tv_core* core, tv_reg* args) {
    tv_string* s = (tv_string*)args[0].ptr;

    if (s->len == 0) {
        ffi_return_string(core, args, "", 0);
        return;
    }

    size_t min_indent = SIZE_MAX;
    size_t i = 0;
    while (i < s->len) {
        size_t indent = 0;
        while (i < s->len && (s->data[i] == ' ' || s->data[i] == '\t')) {
            indent++;
            i++;
        }
        int is_empty = (i >= s->len || s->data[i] == '\n' || s->data[i] == '\r');
        while (i < s->len && s->data[i] != '\n') i++;
        if (i < s->len) i++;

        if (!is_empty && indent < min_indent) {
            min_indent = indent;
        }
    }

    if (min_indent == SIZE_MAX || min_indent == 0) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }

    char* result = malloc(s->len + 1);
    if (TV_UNLIKELY(!result)) {
        ffi_return_string(core, args, (const char*)s->data, s->len);
        return;
    }
    size_t rpos = 0;
    i = 0;
    while (i < s->len) {
        size_t skipped = 0;
        while (skipped < min_indent && i < s->len && (s->data[i] == ' ' || s->data[i] == '\t')) {
            skipped++;
            i++;
        }
        while (i < s->len && s->data[i] != '\n') {
            result[rpos++] = (char)s->data[i++];
        }
        if (i < s->len) {
            result[rpos++] = '\n';
            i++;
        }
    }

    ffi_return_string(core, args, result, rpos);
    free(result);
}



/* ---- byte-buffer writers: std.json's serializer and servers that build a
 * response in place append into a caller's byte[] at an offset. Each returns
 * the offset just past what it wrote, or 0 when the buffer is too short (the
 * caller grows it and calls again); nothing here allocates. ---- */
static int lib_fits(const tv_array* buf, uint64_t off, uint64_t need) {
    return buf && buf->data && off <= (uint64_t)buf->len && need <= (uint64_t)buf->len - off;
}

/* "…" with JSON escapes, the same rules as the old Type-C escaper: quote,
 * backslash, \b \f \n \r \t, other control bytes as \u00xx (lowercase). */
static void ffi_str_json_escape_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array*  buf = (tv_array*)args[0].ptr;
    uint64_t   off = args[1].u64;
    tv_string* s   = (tv_string*)args[2].ptr;
    if (!buf || !s) { args[0].u64 = 0; return; }
    static const char HEX[] = "0123456789abcdef";
    uint64_t need = 2;
    for (uint64_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        if (c == '"' || c == '\\') need += 2;
        else if (c < 0x20) need += (c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t') ? 2 : 6;
        else need += 1;
    }
    if (!lib_fits(buf, off, need)) { args[0].u64 = 0; return; }
    uint8_t* o = buf->data + off;
    *o++ = '"';
    for (uint64_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        if (c == '"')       { *o++ = '\\'; *o++ = '"'; }
        else if (c == '\\') { *o++ = '\\'; *o++ = '\\'; }
        else if (c >= 0x20) { *o++ = c; }
        else if (c == '\b') { *o++ = '\\'; *o++ = 'b'; }
        else if (c == '\f') { *o++ = '\\'; *o++ = 'f'; }
        else if (c == '\n') { *o++ = '\\'; *o++ = 'n'; }
        else if (c == '\r') { *o++ = '\\'; *o++ = 'r'; }
        else if (c == '\t') { *o++ = '\\'; *o++ = 't'; }
        else { *o++ = '\\'; *o++ = 'u'; *o++ = '0'; *o++ = '0'; *o++ = HEX[c >> 4]; *o++ = HEX[c & 15]; }
    }
    *o++ = '"';
    args[0].u64 = off + need;
}

/* Decimal digits of u into tmp[24], right-aligned; returns the start. No
 * snprintf: its buffer and locale tables were 4% of the JSON server's user
 * cycles and 8% of its cold lines. */
static char* lib_udigits(uint64_t u, char* end) {
    char* p = end;
    do { *--p = (char)('0' + (u % 10)); u /= 10; } while (u);
    return p;
}

static void ffi_str_uint_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr;
    uint64_t  off = args[1].u64;
    char tmp[24];
    char* p = lib_udigits(args[2].u64, tmp + sizeof tmp);
    uint64_t n = (uint64_t)(tmp + sizeof tmp - p);
    if (!lib_fits(buf, off, n)) { args[0].u64 = 0; return; }
    memcpy(buf->data + off, p, (size_t)n);
    args[0].u64 = off + n;
}

static void ffi_str_int_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr;
    uint64_t  off = args[1].u64;
    int64_t   i   = args[2].i64;
    char tmp[24];
    uint64_t mag = i < 0 ? (uint64_t)0 - (uint64_t)i : (uint64_t)i;
    char* p = lib_udigits(mag, tmp + sizeof tmp);
    if (i < 0) *--p = '-';
    uint64_t n = (uint64_t)(tmp + sizeof tmp - p);
    if (!lib_fits(buf, off, n)) { args[0].u64 = 0; return; }
    memcpy(buf->data + off, p, (size_t)n);
    args[0].u64 = off + n;
}

/* The first n bytes of src into dst at off. */
static void ffi_str_copy_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* dst = (tv_array*)args[0].ptr;
    uint64_t  off = args[1].u64;
    tv_array* src = (tv_array*)args[2].ptr;
    uint64_t  n   = args[3].u64;
    if (!src || !src->data || n > (uint64_t)src->len || !lib_fits(dst, off, n)) { args[0].u64 = 0; return; }
    memmove(dst->data + off, src->data, (size_t)n);
    args[0].u64 = off + n;
}

/* A new string from the first n bytes of buf. */
static void ffi_str_from_bytes(tv_core* core, tv_reg* args) {
    tv_array* buf = (tv_array*)args[0].ptr;
    uint64_t  n   = args[1].u64;
    if (!buf || !buf->data) { ffi_return_string(core, args, "", 0); return; }
    if (n > (uint64_t)buf->len) n = (uint64_t)buf->len;
    ffi_return_string_lossy(core, args, (const char*)buf->data, (size_t)n);
}

/* ---- one call per JsonWriter step: a leading comma when sep is set, then the
 * piece. Same 0-means-grow contract as the writers above. ---- */
static uint64_t lib_json_escaped_len(const tv_string* s) {
    uint64_t need = 2;
    for (uint64_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        if (c == '"' || c == '\\') need += 2;
        else if (c < 0x20) need += (c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t') ? 2 : 6;
        else need += 1;
    }
    return need;
}
static uint8_t* lib_json_escape_write(uint8_t* o, const tv_string* s) {
    static const char HEX[] = "0123456789abcdef";
    *o++ = '"';
    for (uint64_t i = 0; i < s->len; i++) {
        uint8_t c = s->data[i];
        if (c == '"')       { *o++ = '\\'; *o++ = '"'; }
        else if (c == '\\') { *o++ = '\\'; *o++ = '\\'; }
        else if (c >= 0x20) { *o++ = c; }
        else if (c == '\b') { *o++ = '\\'; *o++ = 'b'; }
        else if (c == '\f') { *o++ = '\\'; *o++ = 'f'; }
        else if (c == '\n') { *o++ = '\\'; *o++ = 'n'; }
        else if (c == '\r') { *o++ = '\\'; *o++ = 'r'; }
        else if (c == '\t') { *o++ = '\\'; *o++ = 't'; }
        else { *o++ = '\\'; *o++ = 'u'; *o++ = '0'; *o++ = '0'; *o++ = HEX[c >> 4]; *o++ = HEX[c & 15]; }
    }
    *o++ = '"';
    return o;
}

/* [,]"key": */
static void ffi_str_json_key_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t off = args[1].u64;
    tv_string* s = (tv_string*)args[2].ptr; int sep = args[3].u64 != 0;
    if (!buf || !s) { args[0].u64 = 0; return; }
    uint64_t need = lib_json_escaped_len(s) + 1 + (sep ? 1 : 0);
    if (!lib_fits(buf, off, need)) { args[0].u64 = 0; return; }
    uint8_t* o = buf->data + off;
    if (sep) *o++ = ',';
    o = lib_json_escape_write(o, s);
    *o++ = ':';
    args[0].u64 = off + need;
}

/* [,]"str" */
static void ffi_str_json_str_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t off = args[1].u64;
    tv_string* s = (tv_string*)args[2].ptr; int sep = args[3].u64 != 0;
    if (!buf || !s) { args[0].u64 = 0; return; }
    uint64_t need = lib_json_escaped_len(s) + (sep ? 1 : 0);
    if (!lib_fits(buf, off, need)) { args[0].u64 = 0; return; }
    uint8_t* o = buf->data + off;
    if (sep) *o++ = ',';
    lib_json_escape_write(o, s);
    args[0].u64 = off + need;
}

/* [,]123 */
static void ffi_str_json_uint_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t off = args[1].u64; int sep = args[3].u64 != 0;
    char tmp[24]; char* p = lib_udigits(args[2].u64, tmp + sizeof tmp);
    uint64_t n = (uint64_t)(tmp + sizeof tmp - p) + (sep ? 1 : 0);
    if (!lib_fits(buf, off, n)) { args[0].u64 = 0; return; }
    uint8_t* o = buf->data + off;
    if (sep) *o++ = ',';
    memcpy(o, p, (size_t)(tmp + sizeof tmp - p));
    args[0].u64 = off + n;
}

/* [,]-123 */
static void ffi_str_json_int_into(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t off = args[1].u64; int64_t i = args[2].i64; int sep = args[3].u64 != 0;
    char tmp[24]; uint64_t mag = i < 0 ? (uint64_t)0 - (uint64_t)i : (uint64_t)i;
    char* p = lib_udigits(mag, tmp + sizeof tmp); if (i < 0) *--p = '-';
    uint64_t n = (uint64_t)(tmp + sizeof tmp - p) + (sep ? 1 : 0);
    if (!lib_fits(buf, off, n)) { args[0].u64 = 0; return; }
    uint8_t* o = buf->data + off;
    if (sep) *o++ = ',';
    memcpy(o, p, (size_t)(tmp + sizeof tmp - p));
    args[0].u64 = off + n;
}

/* [,]null | true | false | { | } | [ | ]  — which = 0..6 */
static void ffi_str_json_lit_into(tv_core* core, tv_reg* args) {
    (void)core;
    static const char* LIT[] = {"null", "true", "false", "{", "}", "[", "]"};
    static const uint8_t LEN[] = {4, 4, 5, 1, 1, 1, 1};
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t off = args[1].u64;
    uint64_t which = args[2].u64; int sep = args[3].u64 != 0;
    if (which > 6) { args[0].u64 = 0; return; }
    uint64_t n = LEN[which] + (sep ? 1 : 0);
    if (!lib_fits(buf, off, n)) { args[0].u64 = 0; return; }
    uint8_t* o = buf->data + off;
    if (sep) *o++ = ',';
    memcpy(o, LIT[which], LEN[which]);
    args[0].u64 = off + n;
}

/* Byte searches and an in-place move over a byte array, for parsers: the
 * hot loops of an HTTP parser are these three, and in machine code they
 * run at a few nanoseconds a byte where a JIT'd byte loop costs twenty.
 * Absent: the search end (`end`) is returned. */
static void ffi_str_find_byte(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t start = args[1].u64, end = args[2].u64;
    uint8_t b = (uint8_t)args[3].u64;
    if (!buf || !buf->data || end > (uint64_t)buf->len || start >= end) { args[0].u64 = end; return; }
    const uint8_t* p = memchr(buf->data + start, b, (size_t)(end - start));
    args[0].u64 = p ? (uint64_t)(p - buf->data) : end;
}

static void ffi_str_find_bytes(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t start = args[1].u64, end = args[2].u64;
    tv_array* pat = (tv_array*)args[3].ptr;
    if (!buf || !buf->data || !pat || !pat->data || end > (uint64_t)buf->len || start >= end
        || (uint64_t)pat->len == 0 || (uint64_t)pat->len > end - start) { args[0].u64 = end; return; }
    const uint8_t* p = tv_memmem(buf->data + start, (size_t)(end - start), pat->data, (size_t)pat->len);
    args[0].u64 = p ? (uint64_t)(p - buf->data) : end;
}

static void ffi_str_copy_within(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t dst = args[1].u64, src = args[2].u64, n = args[3].u64;
    if (!lib_fits(buf, dst, n) || !lib_fits(buf, src, n)) { args[0].u64 = 0; return; }
    memmove(buf->data + dst, buf->data + src, (size_t)n);
    args[0].u64 = dst + n;
}

/* The next decimal number in buf[start, end): non-digits are skipped, the
 * digit run is read, out[0] gets the offset past it and out[1] whether a
 * digit was found. Returns the value. */
static void ffi_str_next_uint(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t start = args[1].u64, end = args[2].u64;
    tv_array* out = (tv_array*)args[3].ptr;
    if (!buf || !buf->data || !out || !out->data || out->len < 2 || out->esize != 8
            || end > (uint64_t)buf->len || start > end) {
        args[0].u64 = 0; return;
    }
    uint64_t* o = (uint64_t*)out->data;
    const uint8_t* p = buf->data;
    uint64_t i = start;
    while (i < end && (p[i] < '0' || p[i] > '9')) i++;
    uint64_t v = 0; int found = 0, over = 0;
    while (i < end && p[i] >= '0' && p[i] <= '9') {
        uint64_t d = (uint64_t)(p[i] - '0');
        if (v > (UINT64_MAX - d) / 10) over = 1;
        else v = v * 10 + d;
        i++; found = 1;
    }
    if (over) { v = 0; found = 0; }
    o[0] = i; o[1] = (uint64_t)found;
    args[0].u64 = v;
}

#define LIBSTRING_NUM_FUNCTIONS 57

static void ffi_str_pad(tv_core* core, tv_reg* args, int at_start) {
    tv_string* s      = (tv_string*)args[0].ptr;
    uint64_t   target = args[1].u64;
    tv_string* fill   = (tv_string*)args[2].ptr;

    size_t s_cp = (size_t)s->char_count;
    if (target <= s_cp || fill->len == 0 || fill->char_count == 0) {
        ffi_return_string(core, args, (const char*)s->data, (size_t)s->len);
        return;
    }

    size_t need     = (size_t)target - s_cp;
    size_t fill_cp  = (size_t)fill->char_count;
    size_t whole    = need / fill_cp;
    size_t rem_cp   = need % fill_cp;
    size_t rem_byte = rem_cp ? str_cp_to_byte_off(fill, (uint64_t)rem_cp) : 0;
    if (whole > (SIZE_MAX - (size_t)s->len - rem_byte - 1) / (size_t)fill->len) {
        fprintf(stderr, "typev: pad result does not fit\n");
        ffi_return_string(core, args, (const char*)s->data, (size_t)s->len);
        return;
    }
    size_t pad_len  = whole * (size_t)fill->len + rem_byte;

    char* result = malloc(pad_len + (size_t)s->len + 1);
    if (!result) { ffi_return_string(core, args, (const char*)s->data, (size_t)s->len); return; }
    size_t rpos = 0;

    if (!at_start) { memcpy(result, s->data, (size_t)s->len); rpos = (size_t)s->len; }
    for (size_t i = 0; i < whole; i++) { memcpy(result + rpos, fill->data, (size_t)fill->len); rpos += (size_t)fill->len; }
    if (rem_byte) { memcpy(result + rpos, fill->data, rem_byte); rpos += rem_byte; }
    if (at_start)  { memcpy(result + rpos, s->data, (size_t)s->len); rpos += (size_t)s->len; }

    ffi_return_string(core, args, result, rpos);
    free(result);
}

static void ffi_str_pad_start(tv_core* core, tv_reg* args) { ffi_str_pad(core, args, 1); }
static void ffi_str_pad_end  (tv_core* core, tv_reg* args) { ffi_str_pad(core, args, 0); }

static tv_ffi_func libstring_functions[LIBSTRING_NUM_FUNCTIONS] = {
    ffi_str_substring,
    ffi_str_slice2,
    ffi_str_slice1,
    ffi_str_substr2,
    ffi_str_nat,
    ffi_str_starts_with2,
    ffi_str_ends_with2,
    ffi_str_contains2,
    ffi_str_index_of2,
    ffi_str_last_index_of2,
    ffi_str_matches,
    ffi_str_search,
    ffi_str_replace_pattern,
    ffi_str_split_by_pattern,
    ffi_str_extract_all,
    ffi_str_replace_first,
    ffi_str_replace_last,
    ffi_str_replace_all,
    ffi_str_trim_chars,
    ffi_str_trim_start_chars,
    ffi_str_trim_end_chars,
    ffi_str_split2,
    ffi_str_split_by_lines,
    ffi_str_split_by_chars,
    ffi_str_split_by_bytes,
    ffi_str_equals,
    ffi_str_equals_ignore_case,
    ffi_str_compare_to_ignore_case,
    ffi_str_to_base64,
    ffi_str_from_base64,
    ffi_str_url_encode,
    ffi_str_url_decode,
    ffi_str_html_encode,
    ffi_str_html_decode,
    ffi_str_to_utf16,
    ffi_str_to_utf32,
    ffi_str_filter,
    ffi_str_truncate2,
    ffi_str_indent_spaces,
    ffi_str_indent_prefix,
    ffi_str_dedent,
    ffi_str_pad_start,
    ffi_str_pad_end,
    ffi_str_json_escape_into,
    ffi_str_uint_into,
    ffi_str_int_into,
    ffi_str_copy_into,
    ffi_str_from_bytes,
    ffi_str_json_key_into,
    ffi_str_json_str_into,
    ffi_str_json_uint_into,
    ffi_str_json_int_into,
    ffi_str_json_lit_into,
    ffi_str_find_byte,
    ffi_str_find_bytes,
    ffi_str_copy_within,
    ffi_str_next_uint,
};

static const char* libstring_method_names[LIBSTRING_NUM_FUNCTIONS] = {
    "substring",
    "slice2",
    "slice1",
    "substr2",
    "nat",
    "starts_with2",
    "ends_with2",
    "contains2",
    "index_of2",
    "last_index_of2",
    "matches",
    "search",
    "replace_pattern",
    "split_by_pattern",
    "extract_all",
    "replace_first",
    "replace_last",
    "replace_all",
    "trim_chars",
    "trim_start_chars",
    "trim_end_chars",
    "split2",
    "split_by_lines",
    "split_by_chars",
    "split_by_bytes",
    "equals",
    "equals_ignore_case",
    "compare_to_ignore_case",
    "to_base64",
    "from_base64",
    "url_encode",
    "url_decode",
    "html_encode",
    "html_decode",
    "to_utf16",
    "to_utf32",
    "filter",
    "truncate2",
    "indent_spaces",
    "indent_prefix",
    "dedent",
    "pad_start",
    "pad_end",
    "json_escape_into",
    "uint_into",
    "int_into",
    "copy_into",
    "from_bytes",
    "json_key_into",
    "json_str_into",
    "json_uint_into",
    "json_int_into",
    "json_lit_into",
    "find_byte",
    "find_bytes",
    "copy_within",
    "next_uint",
};

static tvffi_plugin_method_desc libstring_methods[LIBSTRING_NUM_FUNCTIONS];
static tvffi_plugin_library_desc libstring_lib;
static uint8_t libstring_plugin_init_done = 0;

static void libstring_init_plugin_descriptor(void) {
    uint16_t i;
    if (libstring_plugin_init_done) return;

    for (i = 0; i < (uint16_t)LIBSTRING_NUM_FUNCTIONS; i++) {
        tvffi_plugin_method_desc* m = &libstring_methods[i];
        m->ordinal = i;
        m->reserved = 0;
        m->signature.name = libstring_method_names[i];
        m->signature.flags = 0;
        m->signature.num_args = 0;
        m->signature.num_rets = 0;
        m->fn = libstring_functions[i];
    }

    libstring_lib.abi_version = TVFFI_PLUGIN_ABI_VERSION;
    libstring_lib.library_name = "string";
    libstring_lib.num_methods = (uint16_t)LIBSTRING_NUM_FUNCTIONS;
    libstring_lib.reserved = 0;
    libstring_lib.methods = libstring_methods;
    libstring_plugin_init_done = 1;
}

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    libstring_init_plugin_descriptor();
    return &libstring_lib;
}
