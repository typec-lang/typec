
#ifndef TV_STR_OPS_H
#define TV_STR_OPS_H

#include "typev.h"
#include <stdint.h>

enum {
    STR_SUB_LENGTH       = 0x00,
    STR_SUB_BYTES_LEN    = 0x01,
    STR_SUB_TO_LOWER     = 0x02,
    STR_SUB_TO_UPPER     = 0x03,
    STR_SUB_CAPITALIZE   = 0x04,
    STR_SUB_TRIM         = 0x05,
    STR_SUB_TRIM_START   = 0x06,
    STR_SUB_TRIM_END     = 0x07,
    STR_SUB_IS_EMPTY     = 0x08,
    STR_SUB_IS_BLANK     = 0x09,
    STR_SUB_REVERSE      = 0x0A,
    STR_SUB_CLONE        = 0x0B,
    STR_SUB_TO_BYTES     = 0x0C,
    STR_SUB_TO_INT       = 0x0D,
    STR_SUB_TO_UINT      = 0x0E,
    STR_SUB_TO_FLOAT     = 0x0F,
    STR_SUB_TO_BOOL      = 0x10,
    STR_SUB_HASH_CODE    = 0x11,
    STR_SUB_IS_VALID_UTF8 = 0x12,
    STR_SUB_SWAP_CASE    = 0x13,
    STR_SUB_TO_TITLE     = 0x14,
    STR_SUB_IS_ALPHA     = 0x15,
    STR_SUB_IS_DIGIT     = 0x16,
    STR_SUB_IS_ALNUM     = 0x17,
    STR_SUB_IS_LOWER     = 0x18,
    STR_SUB_IS_UPPER     = 0x19,
    STR_SUB_IS_SPACE     = 0x1A,
    STR_SUB_IS_ASCII     = 0x1B,
    STR_SUB_IS_PRINTABLE = 0x1C,
    STR_SUB_SPLIT_WORDS  = 0x1D,
    STR_SUB_CSTR         = 0x1E,
    STR_SUB_DETACH       = 0x1F,
    /* a message builder's capture, copied into the message's storage (tv_channel.c,
     * tv_message_copy): the operand is a lightweight object or null, not only a string */
    STR_SUB_MESSAGE_COPY = 0x20,
    STR_SUB_UNARY_COUNT  = 0x21,
};

enum {
    STR_SUB_CHAR_AT      = 0x00,
    STR_SUB_CHAR_CODE_AT = 0x01,
    STR_SUB_AT           = 0x02,
    STR_SUB_BYTE_AT      = 0x03,
    STR_SUB_INDEX_OF     = 0x04,
    STR_SUB_LAST_INDEX   = 0x05,
    STR_SUB_CONTAINS     = 0x06,
    STR_SUB_STARTS_WITH  = 0x07,
    STR_SUB_ENDS_WITH    = 0x08,
    STR_SUB_SPLIT        = 0x09,
    STR_SUB_REPEAT       = 0x0A,
    STR_SUB_COMPARE_TO   = 0x0B,
    STR_SUB_COUNT        = 0x0C,
    STR_SUB_REMOVE       = 0x0D,
    STR_SUB_SUBSTR       = 0x0E,
    STR_SUB_TRUNCATE     = 0x0F,
    STR_SUB_PAD_START    = 0x10,
    STR_SUB_PAD_END      = 0x11,
    STR_SUB_JOIN         = 0x12,
    STR_SUB_CP_AT_BYTE   = 0x13,
    STR_SUB_BINARY_COUNT = 0x14,
};

int tv_str_unary_dispatch(tv_core* core, uint8_t sub, uint8_t dest, tv_string* src);

int tv_str_binary_dispatch(tv_core* core, uint8_t sub, uint8_t dest,
                           tv_string* str, tv_reg arg, uint8_t mode);

uint8_t* tv_core_catbuf(tv_core* core, uint64_t need);

const char* tv_str_unary_name(uint8_t sub);
const char* tv_str_binary_name(uint8_t sub);

#define TV_ISTR_EMPTY   0x80
#define TV_ISTR_DELETED 0xFE

uint32_t tv_str_hash(const uint8_t* d, uint64_t len);
uint32_t tv_gc_str_hash(tv_gc* gc, const uint8_t* d, uint64_t len);
tv_string* tv_str_intern_probe(struct tv_gc* gc, const uint8_t* d, uint64_t len, uint32_t h);
void tv_str_intern_insert(struct tv_gc* gc, tv_string* s);
void tv_str_intern_sweep(struct tv_gc* gc);
tv_string* tv_str_intern_new(struct tv_gc* gc, const uint8_t* d, uint64_t len);
int tv_str_from_bytes(struct tv_gc* gc, const uint8_t* d, uint64_t len, uint8_t mode, tv_string** out);

#endif
