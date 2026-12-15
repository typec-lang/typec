/**
 * tc_tvbc.h - Write a typev v18 `.tvbc` binary file.
 *
 * Assembles the sections in loader order (tvloader.c:785-806): Header → Strings →
 * Globals → Struct shapes → Class shapes → Functions → FFI table → Shape-sets pool →
 * Per-function shape descriptors. All integers little-endian, no padding.
 *
 * First slice: scalar functions only — empty strings/globals/structs/classes/FFI,
 * empty GC maps and shape descriptors. Const pool, GC maps, and aggregate shapes come
 * with their lowering slices. Runs on the typev VM (`typev <file.tvbc>`).
 */
#ifndef TC_TVBC_H
#define TC_TVBC_H

#include "tc_ir.h"

struct tv_loaded_program;

/* Build the VM-ready tv_loaded_program directly from the compiler IR (no byte round trip).
 * On success *out_prog is a heap structure the caller frees with tv_program_free. Returns 0
 * on success, non-zero on failure. This is what compile-and-run hands straight to the VM. */
int tc_tvbc_build_program(const tc_ir_program *prog, struct tv_loaded_program **out_prog);

/* Assemble `prog` into a complete .tvbc image on the heap. The entry is the function
 * named "main" (else function 0). On success the caller owns *out_data and frees it.
 * This is what `typec <dir>` hands straight to tv_load_buffer — no file involved. */
int tc_tvbc_build(const tc_ir_program *prog, unsigned char **out_data, size_t *out_size);

/* Same image, written to `path`. Returns 0 on success, non-zero on I/O error. */
int tc_tvbc_write(const tc_ir_program *prog, const char *path);

#endif /* TC_TVBC_H */
