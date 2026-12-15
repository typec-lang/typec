
#include "../typev.h"
#include "../tvbc.h"
#include "../tvobj.h"
#include "../tvgc.h"
#include "../tv_str_ops.h"
#include "../tv_utf8.h"
#include "../tvloader.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>


static void build_function(tv_loaded_function* fn,
                           const uint32_t* const_pool, uint16_t const_count,
                           const uint32_t* code, uint32_t code_count,
                           uint8_t num_params, uint8_t max_reg) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = const_count;
    fn->code_size = code_count;
    fn->num_params = num_params;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = max_reg;

    uint32_t total = const_count + code_count;
    fn->memory = calloc(total, sizeof(uint32_t));
    assert(fn->memory);

    if (const_pool && const_count > 0) {
        memcpy(fn->memory, const_pool, const_count * sizeof(uint32_t));
    }
    memcpy(fn->memory + const_count, code, code_count * sizeof(uint32_t));

    fn->base = fn->memory + const_count;
}

static tv_loaded_program* create_program(uint16_t num_functions,
                                          uint16_t entry_func,
                                          uint16_t num_strings) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->flags = 0;
    prog->num_strings = num_strings;
    if (num_strings > 0) {
        prog->strings = calloc(num_strings, sizeof(tv_loaded_string));
        assert(prog->strings);
    }
    prog->num_globals = 0;
    prog->globals = NULL;
    prog->num_structs = 0;
    prog->struct_shapes = NULL;
    prog->num_classes = 0;
    prog->class_shapes = NULL;
    prog->num_functions = num_functions;
    prog->functions = calloc(num_functions, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = entry_func;
    prog->num_method_slots = 0;
    prog->num_method_names = 0;
    return prog;
}

static void set_string(tv_loaded_program* prog, uint16_t idx,
                       const char* data) {
    assert(idx < prog->num_strings);
    prog->strings[idx].data = (char*)data;
    prog->strings[idx].length = (uint32_t)strlen(data);
}

static void free_program(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        free(prog->functions[i].memory);
    }
    free(prog->functions);
    free(prog->globals);
    free(prog->strings);
    free(prog);
}

static int passed = 0, failed = 0;

#define ASSERT_EQ_I64(actual, expected, msg) do { \
    int64_t _a = (actual), _e = (expected); \
    if (_a != _e) { \
        fprintf(stderr, "  FAIL: %s: got %lld, expected %lld\n", \
                msg, (long long)_a, (long long)_e); \
        failed++; return; \
    } \
} while (0)

#define ASSERT_EQ_U64(actual, expected, msg) do { \
    uint64_t _a = (actual), _e = (expected); \
    if (_a != _e) { \
        fprintf(stderr, "  FAIL: %s: got %llu, expected %llu\n", \
                msg, (unsigned long long)_a, (unsigned long long)_e); \
        failed++; return; \
    } \
} while (0)

#define ASSERT_STR_EQ(str_ptr, expected, msg) do { \
    tv_string* _s = (tv_string*)(str_ptr); \
    if (!_s) { fprintf(stderr, "  FAIL: %s: NULL string\n", msg); failed++; return; } \
    if (_s->len != strlen(expected) || memcmp(_s->data, expected, _s->len) != 0) { \
        fprintf(stderr, "  FAIL: %s: got \"%.*s\" (len=%llu), expected \"%s\"\n", \
                msg, (int)_s->len, _s->data, (unsigned long long)_s->len, expected); \
        failed++; return; \
    } \
} while (0)

#define TEST_PASS(name) do { passed++; printf("  PASS: %s\n", name); } while (0)


static int count_empty_interned(tv_gc* gc) {
    int n = 0;
    if (!gc->strtab) return 0;
    for (uint32_t i = 0; i < gc->strtab_size; i++)
        if (gc->strctl[i] < TV_ISTR_EMPTY && gc->strtab[i]->len == 0) n++;
    return n;
}

static void test_empty_interned_once(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = {
        make_ad(STR_EALLOC, 0, 0),
        make_abc(EXIT, 0, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    /* an empty string reaches the table before the opcode ever runs */
    tv_string* first = tv_string_new_copy(core, NULL, 0);
    assert(first && first->len == 0);
    ASSERT_EQ_I64(count_empty_interned(core->gc), 1, "one empty string to start");

    tv_core_run(core);

    ASSERT_EQ_I64(count_empty_interned(core->gc), 1,
                  "STR_EALLOC put a second empty string in the table");
    if ((tv_string*)core->base[0].ptr != prog->empty_literal) {
        fprintf(stderr, "  FAIL: STR_EALLOC did not load the program's empty literal\n");
        failed++;
        return;
    }

    tv_core_free(core);
    tv_program_free_literals(prog);
    free_program(prog);
    TEST_PASS("test_empty_interned_once");
}


static void test_length(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = {
        make_ad(STR_EALLOC, 0, 0),
        make_abc(EXIT, 0, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, code, 2, 2, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* ascii = tv_string_new_copy(core, "Hello", 5);
    assert(ascii);
    assert(ascii->len == 5);
    assert(ascii->char_count == 5);

    const uint8_t cafe[] = { 'c', 'a', 'f', 0xC3, 0xA9 };
    tv_string* utf8 = tv_string_new_copy(core, cafe, 5);
    assert(utf8);
    assert(utf8->len == 5);
    assert(utf8->char_count == 4);

    tv_str_unary_dispatch(core, STR_SUB_LENGTH, 0, ascii);
    ASSERT_EQ_I64(core->base[0].i64, 5, "ASCII length");

    tv_str_unary_dispatch(core, STR_SUB_LENGTH, 0, utf8);
    ASSERT_EQ_I64(core->base[0].i64, 4, "UTF-8 length");

    tv_str_unary_dispatch(core, STR_SUB_BYTES_LEN, 0, utf8);
    ASSERT_EQ_I64(core->base[0].i64, 5, "UTF-8 bytes length");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_length");
}


static void test_case_ops(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "Hello World", 11);
    assert(src);

    tv_str_unary_dispatch(core, STR_SUB_TO_LOWER, 0, src);
    ASSERT_STR_EQ(core->base[0].ptr, "hello world", "toLower");

    tv_str_unary_dispatch(core, STR_SUB_TO_UPPER, 0, src);
    ASSERT_STR_EQ(core->base[0].ptr, "HELLO WORLD", "toUpper");

    tv_str_unary_dispatch(core, STR_SUB_CAPITALIZE, 0,
                          tv_string_new_copy(core, "hello", 5));
    ASSERT_STR_EQ(core->base[0].ptr, "Hello", "capitalize");

    tv_str_unary_dispatch(core, STR_SUB_SWAP_CASE, 0, src);
    ASSERT_STR_EQ(core->base[0].ptr, "hELLO wORLD", "swapCase");

    tv_str_unary_dispatch(core, STR_SUB_TO_TITLE, 0,
                          tv_string_new_copy(core, "hello world foo", 15));
    ASSERT_STR_EQ(core->base[0].ptr, "Hello World Foo", "toTitle");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_case_ops");
}


static void test_trim(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "  hello  ", 9);
    assert(src);

    tv_str_unary_dispatch(core, STR_SUB_TRIM, 0, src);
    ASSERT_STR_EQ(core->base[0].ptr, "hello", "trim");

    tv_str_unary_dispatch(core, STR_SUB_TRIM_START, 0, src);
    ASSERT_STR_EQ(core->base[0].ptr, "hello  ", "trimStart");

    tv_str_unary_dispatch(core, STR_SUB_TRIM_END, 0, src);
    ASSERT_STR_EQ(core->base[0].ptr, "  hello", "trimEnd");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_trim");
}


static void test_predicates(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* empty = tv_string_new_copy(core, "", 0);
    tv_string* blank = tv_string_new_copy(core, "   ", 3);
    tv_string* alpha = tv_string_new_copy(core, "Hello", 5);
    tv_string* digit = tv_string_new_copy(core, "12345", 5);
    tv_string* alnum = tv_string_new_copy(core, "abc123", 6);

    tv_str_unary_dispatch(core, STR_SUB_IS_EMPTY, 0, empty);
    ASSERT_EQ_I64(core->base[0].i64, 1, "isEmpty(empty)");

    tv_str_unary_dispatch(core, STR_SUB_IS_EMPTY, 0, alpha);
    ASSERT_EQ_I64(core->base[0].i64, 0, "isEmpty(Hello)");

    tv_str_unary_dispatch(core, STR_SUB_IS_BLANK, 0, blank);
    ASSERT_EQ_I64(core->base[0].i64, 1, "isBlank(spaces)");

    tv_str_unary_dispatch(core, STR_SUB_IS_ALPHA, 0, alpha);
    ASSERT_EQ_I64(core->base[0].i64, 1, "isAlpha(Hello)");

    tv_str_unary_dispatch(core, STR_SUB_IS_DIGIT, 0, digit);
    ASSERT_EQ_I64(core->base[0].i64, 1, "isDigit(12345)");

    tv_str_unary_dispatch(core, STR_SUB_IS_ALNUM, 0, alnum);
    ASSERT_EQ_I64(core->base[0].i64, 1, "isAlnum(abc123)");

    tv_str_unary_dispatch(core, STR_SUB_IS_ASCII, 0, alpha);
    ASSERT_EQ_I64(core->base[0].i64, 1, "isAscii(Hello)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_predicates");
}


static void test_char_at(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "Hello", 5);
    assert(src);

    tv_reg arg;
    arg.i64 = 0;
    tv_str_binary_dispatch(core, STR_SUB_CHAR_AT, 0, src, arg, 1);
    ASSERT_STR_EQ(core->base[0].ptr, "H", "charAt(0)");

    arg.u64 = 4;
    tv_str_binary_dispatch(core, STR_SUB_CHAR_AT, 0, src, arg, 2);
    ASSERT_STR_EQ(core->base[0].ptr, "o", "charAt(4) immediate");

    arg.i64 = -1;
    tv_str_binary_dispatch(core, STR_SUB_AT, 0, src, arg, 1);
    ASSERT_STR_EQ(core->base[0].ptr, "o", "at(-1)");

    arg.i64 = 0;
    tv_str_binary_dispatch(core, STR_SUB_CHAR_CODE_AT, 0, src, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, (int64_t)'H', "charCodeAt(0)");

    arg.i64 = 0;
    tv_str_binary_dispatch(core, STR_SUB_BYTE_AT, 0, src, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, (int64_t)'H', "byteAt(0)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_char_at");
}


static void test_index_of(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* haystack = tv_string_new_copy(core, "Hello World", 11);
    tv_string* needle = tv_string_new_copy(core, "World", 5);
    tv_string* prefix = tv_string_new_copy(core, "Hello", 5);

    tv_reg arg;

    arg.ptr = (uintptr_t)needle;
    tv_str_binary_dispatch(core, STR_SUB_INDEX_OF, 0, haystack, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 6, "indexOf(World)");

    tv_str_binary_dispatch(core, STR_SUB_CONTAINS, 0, haystack, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 1, "contains(World)");

    arg.ptr = (uintptr_t)prefix;
    tv_str_binary_dispatch(core, STR_SUB_STARTS_WITH, 0, haystack, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 1, "startsWith(Hello)");

    arg.ptr = (uintptr_t)needle;
    tv_str_binary_dispatch(core, STR_SUB_ENDS_WITH, 0, haystack, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 1, "endsWith(World)");

    tv_string* hay2 = tv_string_new_copy(core, "abcabc", 6);
    tv_string* nee2 = tv_string_new_copy(core, "abc", 3);
    arg.ptr = (uintptr_t)nee2;
    tv_str_binary_dispatch(core, STR_SUB_LAST_INDEX, 0, hay2, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 3, "lastIndexOf(abc)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_index_of");
}


static void test_split_join(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "a,b,c", 5);
    tv_string* delim = tv_string_new_copy(core, ",", 1);

    tv_reg arg;
    arg.ptr = (uintptr_t)delim;
    tv_str_binary_dispatch(core, STR_SUB_SPLIT, 0, src, arg, 1);
    tv_array* arr = (tv_array*)core->base[0].ptr;
    assert(arr);
    ASSERT_EQ_U64(arr->len, 3, "split count");

    uintptr_t* elems = (uintptr_t*)arr->data;
    ASSERT_STR_EQ(elems[0], "a", "split[0]");
    ASSERT_STR_EQ(elems[1], "b", "split[1]");
    ASSERT_STR_EQ(elems[2], "c", "split[2]");

    tv_string* join_delim = tv_string_new_copy(core, "-", 1);
    core->base[1].ptr = (uintptr_t)join_delim;
    arg.ptr = (uintptr_t)arr;
    tv_str_binary_dispatch(core, STR_SUB_JOIN, 1, join_delim, arg, 1);
    ASSERT_STR_EQ(core->base[1].ptr, "a-b-c", "join");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_split_join");
}


static void test_repeat_pad(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "ab", 2);

    tv_reg arg;
    arg.i64 = 3;
    tv_str_binary_dispatch(core, STR_SUB_REPEAT, 0, src, arg, 1);
    ASSERT_STR_EQ(core->base[0].ptr, "ababab", "repeat(3)");

    tv_string* ps = tv_string_new_copy(core, "hi", 2);
    arg.u64 = 6;
    tv_str_binary_dispatch(core, STR_SUB_PAD_START, 0, ps, arg, 2);
    ASSERT_STR_EQ(core->base[0].ptr, "    hi", "padStart(6)");

    tv_string* pe = tv_string_new_copy(core, "hi", 2);
    arg.u64 = 6;
    tv_str_binary_dispatch(core, STR_SUB_PAD_END, 0, pe, arg, 2);
    ASSERT_STR_EQ(core->base[0].ptr, "hi    ", "padEnd(6)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_repeat_pad");
}


static void test_substr_truncate(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "Hello World", 11);

    tv_reg arg;
    arg.i64 = 6;
    tv_str_binary_dispatch(core, STR_SUB_SUBSTR, 0, src, arg, 1);
    ASSERT_STR_EQ(core->base[0].ptr, "World", "substr(6)");

    arg.i64 = 5;
    tv_str_binary_dispatch(core, STR_SUB_TRUNCATE, 0, src, arg, 1);
    ASSERT_STR_EQ(core->base[0].ptr, "Hello", "truncate(5)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_substr_truncate");
}


static void test_parse(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* sint = tv_string_new_copy(core, "-42", 3);
    tv_str_unary_dispatch(core, STR_SUB_TO_INT, 0, sint);
    ASSERT_EQ_I64(core->base[0].i64, -42, "toInt(-42)");

    tv_string* suint = tv_string_new_copy(core, "12345", 5);
    tv_str_unary_dispatch(core, STR_SUB_TO_UINT, 0, suint);
    ASSERT_EQ_U64(core->base[0].u64, 12345, "toUInt(12345)");

    tv_string* sfloat = tv_string_new_copy(core, "3.14", 4);
    tv_str_unary_dispatch(core, STR_SUB_TO_FLOAT, 0, sfloat);
    double val = core->base[0].f64;
    if (val < 3.13 || val > 3.15) {
        fprintf(stderr, "  FAIL: toFloat(3.14): got %f\n", val);
        failed++; return;
    }

    tv_string* strue = tv_string_new_copy(core, "true", 4);
    tv_str_unary_dispatch(core, STR_SUB_TO_BOOL, 0, strue);
    ASSERT_EQ_I64(core->base[0].i64, 1, "toBool(true)");

    tv_string* sfalse = tv_string_new_copy(core, "false", 5);
    tv_str_unary_dispatch(core, STR_SUB_TO_BOOL, 0, sfalse);
    ASSERT_EQ_I64(core->base[0].i64, 0, "toBool(false)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_parse");
}


static void test_hash_deterministic(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* s1 = tv_string_new_copy(core, "hello", 5);
    tv_string* s2 = tv_string_new_copy(core, "hello", 5);
    tv_string* s3 = tv_string_new_copy(core, "world", 5);

    tv_str_unary_dispatch(core, STR_SUB_HASH_CODE, 0, s1);
    uint64_t h1 = core->base[0].u64;

    tv_str_unary_dispatch(core, STR_SUB_HASH_CODE, 0, s2);
    uint64_t h2 = core->base[0].u64;

    tv_str_unary_dispatch(core, STR_SUB_HASH_CODE, 0, s3);
    uint64_t h3 = core->base[0].u64;

    if (h1 != h2) {
        fprintf(stderr, "  FAIL: hash not deterministic: %llu != %llu\n",
                (unsigned long long)h1, (unsigned long long)h2);
        failed++; return;
    }
    if (h1 == h3) {
        fprintf(stderr, "  FAIL: hash collision on different strings\n");
        failed++; return;
    }

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_hash_deterministic");
}


static void test_char_count_cached(void) {
    tv_loaded_program* prog = create_program(1, 0, 1);
    set_string(prog, 0, "abc");
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    uint32_t consts[] = { 0 };
    build_function(&prog->functions[0], consts, 1, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* s1 = tv_string_new_copy(core, "hello", 5);
    assert(s1);
    ASSERT_EQ_U64(s1->len, 5, "new_copy len");
    ASSERT_EQ_U64(s1->char_count, 5, "new_copy char_count");

    const uint8_t utf8[] = { 0xE2, 0x9C, 0x93 };
    tv_string* s2 = tv_string_new_copy(core, utf8, 3);
    assert(s2);
    ASSERT_EQ_U64(s2->len, 3, "new_copy UTF-8 len");
    ASSERT_EQ_U64(s2->char_count, 1, "new_copy UTF-8 char_count");

    tv_string* a = tv_string_new_copy(core, "abc", 3);
    tv_string* b = tv_string_new_copy(core, "def", 3);
    assert(a && b);

    tv_string* cat = (tv_string*)tv_gc_alloc(core->gc,
        sizeof(tv_string) + a->len + b->len + 1, TV_OBJ_STRING);
    assert(cat);
    cat->len = a->len + b->len;
    cat->char_count = a->char_count + b->char_count;
    cat->data = (uint8_t*)(cat + 1);
    memcpy(cat->data, a->data, a->len);
    memcpy(cat->data + a->len, b->data, b->len);
    cat->data[cat->len] = '\0';
    ASSERT_EQ_U64(cat->char_count, 6, "str_cat char_count");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_char_count_cached");
}


static void test_compare_to(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* a = tv_string_new_copy(core, "abc", 3);
    tv_string* b = tv_string_new_copy(core, "abc", 3);
    tv_string* c = tv_string_new_copy(core, "abd", 3);
    tv_string* d = tv_string_new_copy(core, "ab", 2);

    tv_reg arg;

    arg.ptr = (uintptr_t)b;
    tv_str_binary_dispatch(core, STR_SUB_COMPARE_TO, 0, a, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 0, "compareTo(abc,abc)");

    arg.ptr = (uintptr_t)c;
    tv_str_binary_dispatch(core, STR_SUB_COMPARE_TO, 0, a, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, -1, "compareTo(abc,abd)");

    arg.ptr = (uintptr_t)d;
    tv_str_binary_dispatch(core, STR_SUB_COMPARE_TO, 0, a, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 1, "compareTo(abc,ab)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_compare_to");
}


static void test_count_remove(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "abcabcabc", 9);
    tv_string* needle = tv_string_new_copy(core, "abc", 3);

    tv_reg arg;
    arg.ptr = (uintptr_t)needle;

    tv_str_binary_dispatch(core, STR_SUB_COUNT, 0, src, arg, 1);
    ASSERT_EQ_I64(core->base[0].i64, 3, "count(abc)");

    tv_str_binary_dispatch(core, STR_SUB_REMOVE, 0, src, arg, 1);
    ASSERT_STR_EQ(core->base[0].ptr, "abcabc", "remove(abc)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_count_remove");
}


static void test_reverse(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* ascii = tv_string_new_copy(core, "abcde", 5);
    tv_str_unary_dispatch(core, STR_SUB_REVERSE, 0, ascii);
    ASSERT_STR_EQ(core->base[0].ptr, "edcba", "reverse(ASCII)");

    const uint8_t ae[] = { 'a', 0xC3, 0xA9 };
    tv_string* utf8 = tv_string_new_copy(core, ae, 3);
    tv_str_unary_dispatch(core, STR_SUB_REVERSE, 0, utf8);
    tv_string* rev = (tv_string*)core->base[0].ptr;
    assert(rev);
    assert(rev->len == 3);
    assert(rev->data[0] == 0xC3 && rev->data[1] == 0xA9 && rev->data[2] == 'a');

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_reverse");
}


static void test_truncated_utf8_tail(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    /* "e-acute" then a lone 4-byte lead: three bytes of payload claiming six. */
    const uint8_t trunc[] = { 0xC3, 0xA9, 0xF0 };
    tv_string* s = tv_string_new_copy(core, trunc, 3);
    assert(s);
    ASSERT_EQ_U64(s->len, 3, "truncated payload length");
    ASSERT_EQ_U64(s->char_count, 2, "truncated payload codepoint count");

    tv_str_unary_dispatch(core, STR_SUB_REVERSE, 0, s);
    tv_string* rev = (tv_string*)core->base[0].ptr;
    if (!rev) { fprintf(stderr, "  FAIL: reverse returned NULL\n"); failed++; return; }
    ASSERT_EQ_U64(rev->len, 3, "reverse of a truncated tail keeps the byte count");
    if (rev->data[0] != 0xF0 || rev->data[1] != 0xC3 || rev->data[2] != 0xA9) {
        fprintf(stderr, "  FAIL: reverse(C3 A9 F0) = %02X %02X %02X, expected F0 C3 A9\n",
                rev->data[0], rev->data[1], rev->data[2]);
        failed++; return;
    }

    tv_reg one; one.i64 = 1;
    tv_str_binary_dispatch(core, STR_SUB_CHAR_AT, 0, s, one, 1);
    tv_string* at1 = (tv_string*)core->base[0].ptr;
    if (!at1) { fprintf(stderr, "  FAIL: charAt returned NULL\n"); failed++; return; }
    ASSERT_EQ_U64(at1->len, 1, "charAt on a truncated tail stops at the payload end");
    ASSERT_EQ_U64(at1->data[0], 0xF0, "charAt returns the lead byte itself");

    tv_reg neg; neg.i64 = -1;
    tv_str_binary_dispatch(core, STR_SUB_AT, 0, s, neg, 1);
    tv_string* atm1 = (tv_string*)core->base[0].ptr;
    if (!atm1) { fprintf(stderr, "  FAIL: at(-1) returned NULL\n"); failed++; return; }
    ASSERT_EQ_U64(atm1->len, 1, "at(-1) on a truncated tail stops at the payload end");

    tv_reg zero; zero.i64 = 0;
    tv_str_binary_dispatch(core, STR_SUB_CHAR_CODE_AT, 0, s, zero, 1);
    ASSERT_EQ_I64(core->base[0].i64, 0xE9, "charCodeAt(0) is e-acute");
    tv_str_binary_dispatch(core, STR_SUB_CHAR_CODE_AT, 0, s, one, 1);
    ASSERT_EQ_I64(core->base[0].i64, 0xFFFD,
                  "charCodeAt on a truncated tail is the replacement character");

    /* A tail cut mid-sequence rather than at its lead, behind enough bytes to
       reach the unclamped arm of reverse's split loop. */
    const uint8_t deep[] = { 'a', 'b', 'c', 'd', 0xF0, 0x9F, 0x98 };
    tv_string* d = tv_string_new_copy(core, deep, 7);
    assert(d);
    ASSERT_EQ_U64(d->char_count, 5, "four ASCII plus one truncated sequence");

    tv_str_unary_dispatch(core, STR_SUB_REVERSE, 0, d);
    tv_string* drev = (tv_string*)core->base[0].ptr;
    if (!drev) { fprintf(stderr, "  FAIL: reverse returned NULL\n"); failed++; return; }
    ASSERT_EQ_U64(drev->len, 7, "reverse keeps the byte count");
    { const uint8_t want[] = { 0xF0, 0x9F, 0x98, 'd', 'c', 'b', 'a' };
      if (memcmp(drev->data, want, 7) != 0) {
          fprintf(stderr, "  FAIL: reverse kept the truncated tail together wrongly\n");
          failed++; return;
      } }

    tv_reg four; four.i64 = 4;
    tv_str_binary_dispatch(core, STR_SUB_CHAR_AT, 0, d, four, 1);
    tv_string* at4 = (tv_string*)core->base[0].ptr;
    if (!at4) { fprintf(stderr, "  FAIL: charAt returned NULL\n"); failed++; return; }
    ASSERT_EQ_U64(at4->len, 3, "charAt returns the whole truncated tail, not its lead byte");
    tv_str_binary_dispatch(core, STR_SUB_CHAR_CODE_AT, 0, d, four, 1);
    ASSERT_EQ_I64(core->base[0].i64, 0xFFFD, "charCodeAt on the cut sequence");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_truncated_utf8_tail");
}


static void test_repeat_overflow(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* s = tv_string_new_copy(core, "abcdefgh", 8);
    assert(s && s->len == 8);

    /* 8 * 2^61 is exactly 2^64. */
    tv_reg wrap; wrap.i64 = (int64_t)1 << 61;
    int rc = tv_str_binary_dispatch(core, STR_SUB_REPEAT, 0, s, wrap, 1);
    ASSERT_EQ_I64(rc, -1, "repeat refuses a count whose product wraps");

    /* The largest count whose product fits, but whose cell does not. A guard
       that omitted the header term would admit this one. */
    tv_reg just_over; just_over.i64 = (int64_t)(UINT64_MAX / 8);
    rc = tv_str_binary_dispatch(core, STR_SUB_REPEAT, 0, s, just_over, 1);
    ASSERT_EQ_I64(rc, -1, "repeat refuses a product that overflows the cell size");

    /* Admitted by the guard, then refused by the collector's 1 GB cap. */
    tv_reg huge; huge.i64 = 1000000000;
    rc = tv_str_binary_dispatch(core, STR_SUB_REPEAT, 0, s, huge, 1);
    ASSERT_EQ_I64(rc, -1, "repeat refuses 8 GB at the single-object cap");

    /* An empty receiver passes any size test, so it needs its own arm. */
    tv_string* empty = tv_string_new_copy(core, NULL, 0);
    assert(empty && empty->len == 0);
    tv_reg big; big.i64 = INT64_MAX;
    rc = tv_str_binary_dispatch(core, STR_SUB_REPEAT, 0, empty, big, 1);
    ASSERT_EQ_I64(rc, 0, "repeating an empty string returns rather than looping");
    ASSERT_EQ_U64(((tv_string*)core->base[0].ptr)->len, 0, "and yields the empty string");

    tv_reg three; three.i64 = 3;
    rc = tv_str_binary_dispatch(core, STR_SUB_REPEAT, 0, s, three, 1);
    ASSERT_EQ_I64(rc, 0, "repeat of three succeeds");
    ASSERT_STR_EQ(core->base[0].ptr, "abcdefghabcdefghabcdefgh", "repeat(3)");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_repeat_overflow");
}


static void test_empty_fold_on_a_cold_core(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    static const uint8_t subs[] = {
        STR_SUB_TO_LOWER, STR_SUB_TO_UPPER, STR_SUB_CAPITALIZE,
        STR_SUB_SWAP_CASE, STR_SUB_TO_TITLE, STR_SUB_REVERSE,
    };
    for (unsigned i = 0; i < sizeof subs / sizeof subs[0]; i++) {
        tv_core* cold = tv_core_init(prog);
        assert(cold);
        tv_string* e = tv_string_new_copy(cold, NULL, 0);
        assert(e);
        int rc = tv_str_unary_dispatch(cold, subs[i], 0, e);
        if (rc != 0) {
            fprintf(stderr, "  FAIL: sub-op %u on an empty string failed on a cold core\n",
                    subs[i]);
            failed++; return;
        }
        ASSERT_EQ_U64(((tv_string*)cold->base[0].ptr)->len, 0, "fold of empty is empty");
        tv_core_free(cold);
    }
    free_program(prog);
    TEST_PASS("test_empty_fold_on_a_cold_core");
}


static void test_empty_concat_on_a_cold_core(void) {
    /* Concatenation stages zero bytes too, and reaches the buffer through a
       different helper than the folds do. */
    tv_loaded_program* cat = create_program(1, 0, 0);
    uint32_t cat_code[] = {
        make_ad(STR_EALLOC, 0, 0),
        make_ad(STR_EALLOC, 1, 0),
        make_abc(STR_CAT_S_R, 2, 0, 1),
        make_abc(EXIT, 0, 0, 0),
    };
    build_function(&cat->functions[0], NULL, 0, cat_code, 4, 0, 10);

    tv_core* ccore = tv_core_init(cat);
    assert(ccore);
    int crc = tv_core_run(ccore);
    if (crc < 0) {
        fprintf(stderr, "  FAIL: concatenating two empty strings failed on a cold core\n");
        failed++; return;
    }
    ASSERT_EQ_U64(((tv_string*)ccore->base[2].ptr)->len, 0, "empty + empty is empty");

    tv_core_free(ccore);
    free_program(cat);
    TEST_PASS("test_empty_concat_on_a_cold_core");
}


static void test_join_rejects_bad_arrays(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* sep = tv_string_new_copy(core, ",", 1);
    assert(sep);

    /* A byte array: one byte per element, and not pointer-typed. */
    tv_array* bytes = tv_array_new_u8_copy(core, (const uint8_t*)"abcdefgh", 8);
    assert(bytes);
    ASSERT_EQ_U64(((tv_obj_header*)bytes)->type, TV_OBJ_ARRAY, "byte array is not pointer-typed");
    tv_reg barg; barg.ptr = (uintptr_t)bytes;
    int rc = tv_str_binary_dispatch(core, STR_SUB_JOIN, 0, sep, barg, 1);
    ASSERT_EQ_I64(rc, -1, "join refuses an array that is not pointer-typed");

    /* A string is not an array at all. */
    tv_reg sarg; sarg.ptr = (uintptr_t)sep;
    rc = tv_str_binary_dispatch(core, STR_SUB_JOIN, 0, sep, sarg, 1);
    ASSERT_EQ_I64(rc, -1, "join refuses an object that is not an array");

    /* Pointer-tagged, but a one-byte stride: the tag alone would admit it and
       the join would then read eight bytes per element. */
    tv_array* narrow = (tv_array*)tv_gc_alloc(core->gc,
        sizeof(tv_array) + 8, TV_OBJ_ARRAY_PTR);
    assert(narrow);
    narrow->len = 8; narrow->cap = 8; narrow->isptr = 1;
    narrow->esize = 1; narrow->ext_flags = 0; narrow->nullbm = NULL;
    narrow->bufring_buf_id = 0;
    narrow->data = (uint8_t*)(narrow + 1);
    memcpy(narrow->data, "ABCDEFGH", 8);
    tv_reg narg; narg.ptr = (uintptr_t)narrow;
    rc = tv_str_binary_dispatch(core, STR_SUB_JOIN, 0, sep, narg, 1);
    ASSERT_EQ_I64(rc, -1, "join refuses a pointer array whose stride is not a pointer");

    /* A pointer array holding something that is not a string. */
    tv_array* wrong = (tv_array*)tv_gc_alloc(core->gc,
        sizeof(tv_array) + sizeof(uintptr_t), TV_OBJ_ARRAY_PTR);
    assert(wrong);
    wrong->len = 1; wrong->cap = 1; wrong->isptr = 1;
    wrong->esize = sizeof(uintptr_t); wrong->ext_flags = 0; wrong->nullbm = NULL;
    wrong->bufring_buf_id = 0;
    wrong->data = (uint8_t*)(wrong + 1);
    ((uintptr_t*)wrong->data)[0] = (uintptr_t)bytes;
    tv_reg warg; warg.ptr = (uintptr_t)wrong;
    rc = tv_str_binary_dispatch(core, STR_SUB_JOIN, 0, sep, warg, 1);
    ASSERT_EQ_I64(rc, -1, "join refuses an element that is not a string");

    /* A pointer array with a null slot. */
    tv_array* ptrs = (tv_array*)tv_gc_alloc(core->gc,
        sizeof(tv_array) + 3 * sizeof(uintptr_t), TV_OBJ_ARRAY_PTR);
    assert(ptrs);
    ptrs->len = 3; ptrs->cap = 3; ptrs->isptr = 1;
    ptrs->esize = sizeof(uintptr_t); ptrs->ext_flags = 0; ptrs->nullbm = NULL;
    ptrs->bufring_buf_id = 0;
    ptrs->data = (uint8_t*)(ptrs + 1);
    uintptr_t* slots = (uintptr_t*)ptrs->data;
    slots[0] = (uintptr_t)tv_string_new_copy(core, "a", 1);
    slots[1] = 0;
    slots[2] = (uintptr_t)tv_string_new_copy(core, "c", 1);
    tv_reg parg; parg.ptr = (uintptr_t)ptrs;
    rc = tv_str_binary_dispatch(core, STR_SUB_JOIN, 0, sep, parg, 1);
    ASSERT_EQ_I64(rc, -1, "join refuses a null element");

    /* The same array with the slot filled still joins. */
    slots[1] = (uintptr_t)tv_string_new_copy(core, "b", 1);
    rc = tv_str_binary_dispatch(core, STR_SUB_JOIN, 0, sep, parg, 1);
    ASSERT_EQ_I64(rc, 0, "join of three strings succeeds");
    ASSERT_STR_EQ(core->base[0].ptr, "a,b,c", "join result");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_join_rejects_bad_arrays");
}


static void test_split_words(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);

    tv_string* src = tv_string_new_copy(core, "  hello  world  foo  ", 21);
    tv_str_unary_dispatch(core, STR_SUB_SPLIT_WORDS, 0, src);

    tv_array* arr = (tv_array*)core->base[0].ptr;
    assert(arr);
    ASSERT_EQ_U64(arr->len, 3, "splitWords count");

    uintptr_t* elems = (uintptr_t*)arr->data;
    ASSERT_STR_EQ(elems[0], "hello", "splitWords[0]");
    ASSERT_STR_EQ(elems[1], "world", "splitWords[1]");
    ASSERT_STR_EQ(elems[2], "foo", "splitWords[2]");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_split_words");
}


static int table_full(tv_gc* gc) {
    int n = 0;
    if (!gc->strtab) return 0;
    for (uint32_t i = 0; i < gc->strtab_size; i++)
        if (gc->strctl[i] < TV_ISTR_EMPTY) n++;
    return n;
}

static int table_finds(tv_gc* gc, tv_string* s) {
    uint32_t h = tv_gc_str_hash(gc, s->data, s->len);
    return tv_str_intern_probe(gc, s->data, s->len, h) == s;
}

#define KEEP_N 1500
#define COPY_OPS 400

static void test_copy_results_keep_the_table(void) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);

    tv_core* core = tv_core_init(prog);
    assert(core);
    tv_gc* gc = core->gc;
    gc->alloc_trip = INT64_MAX / 2;
    gc->in_stress = 1;

    static tv_string* keep[KEEP_N];
    char buf[32];
    for (int i = 0; i < KEEP_N; i++) {
        int n = snprintf(buf, sizeof buf, "key-%d", i);
        keep[i] = tv_string_new_copy(core, buf, (size_t)n);
        assert(keep[i]);
    }
    tv_string* empty = tv_string_new_copy(core, NULL, 0);
    int before = table_full(gc);
    ASSERT_EQ_I64(before, (int)gc->strtab_count, "count matches the full slots before");

    for (int i = 0; i < COPY_OPS; i++) {
        int n = snprintf(buf, sizeof buf, "  key-%d  ", i);
        tv_string* src = tv_string_new_copy(core, buf, (size_t)n);
        assert(src);
        tv_str_unary_dispatch(core, STR_SUB_TRIM, 0, src);
        tv_string* r = (tv_string*)core->base[0].ptr;
        if (r != keep[i]) {
            fprintf(stderr, "  FAIL: trim %d did not return the interned string\n", i);
            failed++; return;
        }
        tv_reg zero; zero.i64 = 0;
        tv_str_binary_dispatch(core, STR_SUB_CHAR_AT, 0, keep[i], zero, 0);
        ASSERT_STR_EQ(core->base[0].ptr, "k", "charAt 0");
        tv_reg far; far.i64 = 1000;
        tv_str_binary_dispatch(core, STR_SUB_CHAR_AT, 0, keep[i], far, 0);
        if ((tv_string*)core->base[0].ptr != empty) {
            fprintf(stderr, "  FAIL: charAt out of range %d did not return the interned empty string\n", i);
            failed++; return;
        }
        tv_reg two; two.i64 = 2;
        tv_str_binary_dispatch(core, STR_SUB_SUBSTR, 0, keep[i], two, 0);
        tv_string* sub = (tv_string*)core->base[0].ptr;
        if (!table_finds(gc, sub)) {
            fprintf(stderr, "  FAIL: substr result %d is not findable in the table\n", i);
            failed++; return;
        }
    }

    int lost = 0;
    for (int i = 0; i < KEEP_N; i++) if (!table_finds(gc, keep[i])) lost++;
    ASSERT_EQ_I64(lost, 0, "interned strings no longer found after trim/charAt/substr");
    ASSERT_EQ_I64(table_finds(gc, empty), 1, "the empty string is still findable");
    ASSERT_EQ_I64(table_full(gc), (int)gc->strtab_count, "count matches the full slots after");
    ASSERT_EQ_I64(count_empty_interned(gc), 1, "one empty string in the table");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_copy_results_keep_the_table");
}


static int table_deleted(tv_gc* gc) {
    int n = 0;
    for (uint32_t i = 0; i < gc->strtab_size; i++)
        if (gc->strctl[i] == TV_ISTR_DELETED) n++;
    return n;
}

static int table_has_deleted_beside_empty(tv_gc* gc) {
    for (uint32_t g = 0; g < gc->strtab_size / 8; g++) {
        int empty = 0, deleted = 0;
        for (uint32_t i = g * 8; i < g * 8 + 8; i++) {
            if (gc->strctl[i] == TV_ISTR_EMPTY) empty = 1;
            if (gc->strctl[i] == TV_ISTR_DELETED) deleted = 1;
        }
        if (empty && deleted) return 1;
    }
    return 0;
}

static tv_string* table_lookup(tv_gc* gc, const char* d, size_t n) {
    uint32_t h = tv_gc_str_hash(gc, (const uint8_t*)d, n);
    return tv_str_intern_probe(gc, (const uint8_t*)d, n, h);
}

static tv_core* intern_test_core(tv_loaded_program** prog_out) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_abc(EXIT, 0, 0, 0) };
    build_function(&prog->functions[0], NULL, 0, code, 1, 0, 10);
    tv_core* core = tv_core_init(prog);
    assert(core);
    core->gc->alloc_trip = INT64_MAX / 2;
    core->gc->in_stress = 1;
    *prog_out = prog;
    return core;
}

#define SWEEP_N 800
#define SWEEP_KEPT 100

static void test_sweep_frees_slots_and_rebuild_drops_deleted(void) {
    tv_loaded_program* prog;
    tv_core* core = intern_test_core(&prog);
    tv_gc* gc = core->gc;

    static tv_string* kept[SWEEP_KEPT];
    char buf[32];
    for (int i = 0; i < SWEEP_N; i++) {
        int n = snprintf(buf, sizeof buf, "sw-%d", i);
        tv_string* s = tv_string_new_copy(core, buf, (size_t)n);
        assert(s);
        if (i % 8 == 0) {
            int pinned = tvgc_note_immortal(gc, s);
            assert(pinned); (void)pinned;
            kept[i / 8] = s;
        }
    }
    ASSERT_EQ_I64(gc->strtab_size, 1024, "800 strings fit the first table");
    ASSERT_EQ_I64(gc->strtab_count, SWEEP_N, "every string was counted");
    ASSERT_EQ_I64(gc->strtab_tombs, 0, "no deleted slot before any sweep");

    gc->is_major = 1;
    tv_gc_collect(gc, core);

    ASSERT_EQ_I64(gc->strtab_count, SWEEP_KEPT, "the sweep removed the dead strings from the count");
    ASSERT_EQ_I64(table_full(gc), SWEEP_KEPT, "the full slots are the kept strings");
    ASSERT_EQ_I64(table_deleted(gc), (int)gc->strtab_tombs, "the deleted count matches the deleted slots");
    ASSERT_EQ_I64(table_has_deleted_beside_empty(gc), 0, "a group with an empty slot has no deleted slot");
    if (gc->strtab_tombs == 0 || gc->strtab_tombs >= SWEEP_N - SWEEP_KEPT) {
        fprintf(stderr, "  FAIL: the sweep did not produce both empty and deleted slots (%u deleted)\n",
                (unsigned)gc->strtab_tombs);
        failed++; return;
    }
    for (int i = 0; i < SWEEP_N; i++) {
        int n = snprintf(buf, sizeof buf, "sw-%d", i);
        tv_string* found = table_lookup(gc, buf, (size_t)n);
        tv_string* want = (i % 8 == 0) ? kept[i / 8] : NULL;
        if (found != want) {
            fprintf(stderr, "  FAIL: after the sweep, string %d: kept ones must be found, dead ones must not\n", i);
            failed++; return;
        }
    }

    int rebuilt = 0, serial = 0;
    for (int round = 0; round < 64 && !rebuilt; round++) {
        while (gc->strtab_count + gc->strtab_tombs < 895) {
            int n = snprintf(buf, sizeof buf, "tmp-%d", serial++);
            tv_string* tmp = tv_string_new_copy(core, buf, (size_t)n);
            assert(tmp); (void)tmp;
        }
        gc->is_major = 1;
        tv_gc_collect(gc, core);
        ASSERT_EQ_I64(gc->strtab_count, SWEEP_KEPT, "a churn sweep leaves only the kept strings");
        ASSERT_EQ_I64(table_deleted(gc), (int)gc->strtab_tombs, "deleted count matches after a churn sweep");
        ASSERT_EQ_I64(table_has_deleted_beside_empty(gc), 0, "the group rule holds after a churn sweep");
        for (int i = 0; i < SWEEP_KEPT; i++) {
            int n = snprintf(buf, sizeof buf, "sw-%d", i * 8);
            if (table_lookup(gc, buf, (size_t)n) != kept[i]) {
                fprintf(stderr, "  FAIL: kept string %d is not found after churn sweep %d\n", i, round);
                failed++; return;
            }
        }
        while (!rebuilt && gc->strtab_count < 448) {
            int n = snprintf(buf, sizeof buf, "tmp-%d", serial++);
            uint32_t before = gc->strtab_tombs;
            tv_string* tmp = tv_string_new_copy(core, buf, (size_t)n);
            assert(tmp); (void)tmp;
            if (before > 1 && gc->strtab_tombs == 0) rebuilt = 1;
        }
        gc->is_major = 1;
        tv_gc_collect(gc, core);
    }
    ASSERT_EQ_I64(rebuilt, 1, "deleted slots filled the table and an insert rebuilt it");
    ASSERT_EQ_I64(gc->strtab_size, 1024, "with few live strings the rebuild keeps the size");
    ASSERT_EQ_I64(table_full(gc), (int)gc->strtab_count, "count matches the full slots after the rebuild");
    ASSERT_EQ_I64(table_deleted(gc), (int)gc->strtab_tombs, "deleted count matches after the rebuild");
    ASSERT_EQ_I64(table_has_deleted_beside_empty(gc), 0, "the group rule holds after the rebuild");
    for (int i = 0; i < SWEEP_KEPT; i++) {
        int n = snprintf(buf, sizeof buf, "sw-%d", i * 8);
        if (table_lookup(gc, buf, (size_t)n) != kept[i]) {
            fprintf(stderr, "  FAIL: kept string %d is not found after the rebuild\n", i);
            failed++; return;
        }
    }

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_sweep_frees_slots_and_rebuild_drops_deleted");
}

#define GROW_N 5000

static void test_table_doubles_when_live_strings_fill_it(void) {
    tv_loaded_program* prog;
    tv_core* core = intern_test_core(&prog);
    tv_gc* gc = core->gc;

    static tv_string* all[GROW_N];
    char buf[32];
    for (int i = 0; i < GROW_N; i++) {
        int n = snprintf(buf, sizeof buf, "gr-%d", i);
        all[i] = tv_string_new_copy(core, buf, (size_t)n);
        assert(all[i]);
        if (i == 895) ASSERT_EQ_I64(gc->strtab_size, 1024, "896 strings still fit 1024 slots");
        if (i == 896) ASSERT_EQ_I64(gc->strtab_size, 2048, "the 897th string doubles the table");
    }
    ASSERT_EQ_I64(gc->strtab_size, 8192, "5000 live strings need 8192 slots");
    ASSERT_EQ_I64(gc->strtab_count, GROW_N, "every string was counted");
    ASSERT_EQ_I64(table_full(gc), GROW_N, "every string has a full slot");
    ASSERT_EQ_I64(gc->strtab_tombs, 0, "growth leaves no deleted slot");
    for (int i = 0; i < GROW_N; i++) {
        int n = snprintf(buf, sizeof buf, "gr-%d", i);
        if (table_lookup(gc, buf, (size_t)n) != all[i]) {
            fprintf(stderr, "  FAIL: string %d is not found after growth\n", i);
            failed++; return;
        }
    }

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_table_doubles_when_live_strings_fill_it");
}

#define DENSE_N 40
#define DENSE_LEN 40

static void test_dense_switch_rehashes_the_table(void) {
    tv_loaded_program* prog;
    tv_core* core = intern_test_core(&prog);
    tv_gc* gc = core->gc;

    static tv_string* pre[100];
    static tv_string* fam[DENSE_N];
    char buf[64];
    for (int i = 0; i < 100; i++) {
        int n = snprintf(buf, sizeof buf, "pre-%d", i);
        pre[i] = tv_string_new_copy(core, buf, (size_t)n);
        assert(pre[i]);
    }

    uint32_t fast = 0;
    for (int i = 0; i < DENSE_N; i++) {
        memset(buf, 'a', DENSE_LEN);
        buf[8] = (char)('0' + i / 10);
        buf[9] = (char)('0' + i % 10);
        if (!gc->strhash_dense) {
            uint32_t h = tv_gc_str_hash(gc, (const uint8_t*)buf, DENSE_LEN);
            if (i == 0) fast = h;
            ASSERT_EQ_U64(h, fast, "the family shares one fast hash");
        }
        fam[i] = tv_string_new_copy(core, buf, DENSE_LEN);
        assert(fam[i]);
        if (i == 32) ASSERT_EQ_I64(gc->strhash_dense, 0, "32 collisions do not switch the hash");
        if (i == 33) ASSERT_EQ_I64(gc->strhash_dense, 1, "the 33rd collision switches to the dense hash");
    }

    ASSERT_EQ_I64(gc->strtab_count, 100 + DENSE_N, "every string was counted");
    ASSERT_EQ_I64(table_full(gc), 100 + DENSE_N, "every string has a full slot");
    int distinct = 0;
    for (int i = 0; i < DENSE_N; i++) {
        ASSERT_EQ_U64(fam[i]->hash, tv_gc_str_hash(gc, fam[i]->data, fam[i]->len),
                      "a stored hash is the dense hash after the switch");
        if (fam[i]->hash != fam[0]->hash) distinct++;
        if (table_lookup(gc, (const char*)fam[i]->data, fam[i]->len) != fam[i]) {
            fprintf(stderr, "  FAIL: family string %d is not found after the dense switch\n", i);
            failed++; return;
        }
    }
    ASSERT_EQ_I64(distinct, DENSE_N - 1, "the dense hash separates the family");
    for (int i = 0; i < 100; i++) {
        if (table_lookup(gc, (const char*)pre[i]->data, pre[i]->len) != pre[i]) {
            fprintf(stderr, "  FAIL: earlier string %d is not found after the dense switch\n", i);
            failed++; return;
        }
    }

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_dense_switch_rehashes_the_table");
}

static void test_reset_empties_the_table_and_keeps_its_memory(void) {
    tv_loaded_program* prog;
    tv_core* core = intern_test_core(&prog);
    tv_gc* gc = core->gc;

    char buf[32];
    for (int i = 0; i < 3000; i++) {
        int n = snprintf(buf, sizeof buf, "rs-%d", i);
        tv_string* s = tv_string_new_copy(core, buf, (size_t)n);
        assert(s); (void)s;
    }
    ASSERT_EQ_I64(gc->strtab_size, 4096, "3000 live strings need 4096 slots");

    tv_gc_reset(gc);

    ASSERT_EQ_I64(gc->strtab_size, 4096, "the reset keeps the table's size");
    ASSERT_EQ_I64(gc->strtab_count, 0, "the reset clears the count");
    ASSERT_EQ_I64(gc->strtab_tombs, 0, "the reset clears the deleted count");
    for (uint32_t i = 0; i < gc->strtab_size; i++) {
        if (gc->strctl[i] != TV_ISTR_EMPTY) {
            fprintf(stderr, "  FAIL: slot %u is not empty after the reset\n", (unsigned)i);
            failed++; return;
        }
    }
    for (int i = 0; i < 3000; i++) {
        int n = snprintf(buf, sizeof buf, "rs-%d", i);
        if (table_lookup(gc, buf, (size_t)n)) {
            fprintf(stderr, "  FAIL: string %d is still found after the reset\n", i);
            failed++; return;
        }
    }
    gc->alloc_trip = INT64_MAX / 2;
    gc->in_stress = 1;
    tv_string* again = tv_string_new_copy(core, "rs-7", 4);
    assert(again);
    ASSERT_EQ_I64(gc->strtab_count, 1, "the table takes a string again after the reset");
    ASSERT_EQ_I64(table_lookup(gc, "rs-7", 4) == again, 1, "and finds it");

    tv_core_free(core);
    free_program(prog);
    TEST_PASS("test_reset_empties_the_table_and_keeps_its_memory");
}


int main(void) {
    printf("=== String Operations Tests ===\n");

    test_empty_interned_once();
    test_length();
    test_case_ops();
    test_trim();
    test_predicates();
    test_char_at();
    test_index_of();
    test_split_join();
    test_repeat_pad();
    test_substr_truncate();
    test_parse();
    test_hash_deterministic();
    test_char_count_cached();
    test_compare_to();
    test_count_remove();
    test_reverse();
    test_truncated_utf8_tail();
    test_repeat_overflow();
    test_empty_fold_on_a_cold_core();
    test_empty_concat_on_a_cold_core();
    test_join_rejects_bad_arrays();
    test_split_words();
    test_copy_results_keep_the_table();
    test_sweep_frees_slots_and_rebuild_drops_deleted();
    test_table_doubles_when_live_strings_fill_it();
    test_dense_switch_rehashes_the_table();
    test_reset_empties_the_table_and_keeps_its_memory();

    printf("\n=== Results: %d passed, %d failed ===\n", passed, failed);
    return failed > 0 ? 1 : 0;
}
