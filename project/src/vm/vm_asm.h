
#ifndef VM_ASM_H
#define VM_ASM_H

#include "typev.h"

struct tv_channel;
typedef struct tv_channel tv_channel;
struct tv_process;
struct tv_runtime;
struct tv_proc_wrapper;


void** tv_asm_dispatch_init(void);

int tv_core_run_asm(tv_core* core);

void tv_set_null_deref_error(tv_core* core, const uint32_t* pc);

void tv_op_throw(tv_core* core, void* msg, uint8_t code);
void tv_set_index_oob_error(tv_core* core, const uint32_t* pc, uint64_t idx, uint64_t len);

void tv_null_trap_install(void* stub_addr);
void tv_null_trap_thread_init(void);




void* tv_op_struct_alloc(tv_core* core, uint32_t shape_id);

void* tv_op_class_alloc(tv_core* core, uint32_t shape_id);

void* tv_op_array_alloc(tv_core* core, uint64_t len, uint8_t shape_byte);

void* tv_op_array_slice(tv_core* core, tv_array* src,
                        uint64_t start, uint64_t end);

int  tv_op_array_extend_from(tv_core* core, tv_array* dest,
                             tv_array* src, uint64_t start);

void* tv_op_str_alloc(tv_core* core, uint32_t str_idx);

void* tv_op_closure_alloc(tv_core* core, uint16_t d);
void* tv_asm_closure_alloc_raw(tv_gc* gc, tv_loaded_program* prog, uint32_t func_idx,
                               uint8_t env_size, uint8_t offset, int nogc);

/* replies for `when` expressions: ASK_TOKEN / ASK_REPLY / ASK_WAIT */
uint64_t tv_op_ask_token(tv_core* core);
void     tv_op_ask_reply(tv_core* core, uint64_t token, tv_reg value, uint32_t nb, uint32_t mode);
int      tv_op_ask_wait(tv_core* core, uint64_t token, uint8_t dst, uint64_t status);   /* 0 value in R[dst], 2 parked,
                                                                                     * -1 killed or no answer will come */
void     tv_ask_fail(struct tv_runtime* rt, uint64_t token);              /* an owner's end: this token's asker fails */
void     tv_set_owner_gone_error(struct tv_process* p, const char* why);

/* A closure image: a closure whose upvalues are all scalars, kept outside any heap so a
 * channel can carry it (tv_channel.h, TV_CHAN_IMAGE; tv_mailbox.c for the compact form). */
typedef struct tv_closure_image {
    tv_obj_header header;        /* type = TV_OBJ_IMAGE; the rest unused */
    uint16_t func_index;
    uint8_t  envsize;
    uint8_t  offset;
    uint8_t  fill;               /* upvalues pushed so far (IMG_PUSH) */
    uint8_t  upbm[32];           /* the null bits of the upvalues (256 at most) */
    tv_reg   ups[];
} tv_closure_image;
/* the closure a delivered body runs in, written into R[reg]: a serving process's resident
 * closure refilled, else a fresh one; its ups and upbm are the caller's to fill */
struct tv_closure* tv_closure_for_image(tv_core* core, uint8_t reg, uint16_t func_index,
                                        uint8_t envsize, uint8_t offset, int resident);
/* a malloc'd image from its parts (upbm: the first (envsize + 7) / 8 null-bit bytes) */
void* tv_closure_image_from_parts(uint16_t func_index, uint8_t envsize, uint8_t offset,
                                  const uint8_t* upbm, const tv_reg* ups);

/* closure images built directly (IMG_ALLOC / IMG_PUSH) */
void* tv_op_image_alloc(tv_core* core, uint32_t d);                    /* NULL: bad function index or out of memory */
int   tv_op_image_push(void* image, tv_reg value, int is_null);         /* 0: not an image, or already full */
/* MB_POST: words = the instruction's words after the first; the send's status, TV_CHAN_BLOCKED,
 * TV_CHAN_KILLED, or -1 for a bad function index */
int   tv_op_mb_post(tv_core* core, const uint32_t* words, uint8_t chan_reg, uint8_t status_reg, uint8_t ncaps);
/* SERVE: 0 with *next_pc (the body's first instruction, or past SERVE once the mailbox is done),
 * TV_PREEMPT, TV_BLOCKED or TV_RUN_ERROR */
int   tv_op_serve(tv_core* core, uint32_t* serve_pc, uint32_t** next_pc);
/* ASK: 0 with *next_pc past its ASK_WAIT, TV_BLOCKED or TV_RUN_ERROR */
int   tv_op_ask(tv_core* core, uint32_t* ask_pc, uint32_t** next_pc);
/* SHARED_SPAWN: the owner's process handle, or NULL */
void* tv_op_shared_spawn(tv_core* core, struct tv_channel* rx, void* thunk, int ptr);
/* CLOSE_ON_DROP: the channel closes when the object is collected (a drop hook of the process) */
int   tv_op_close_on_drop(tv_core* core, void* obj, tv_channel* ch);            /* 0: null operand or out of memory */
int   tv_drop_hooks_fire(struct tv_runtime* rt, void* obj);                     /* 1 when a hook fired for obj */
void  tv_drop_hooks_destroy(struct tv_runtime* rt);                             /* at the runtime's end */

void* tv_op_coro_alloc(tv_core* core, uint16_t d);

void* tv_op_coro_alloc_from(tv_core* core, tv_closure* cl);

void* tv_op_chan_new(tv_core* core, uint64_t capacity, int mailbox);   /* mailbox: `mailbox<T>(cap)` */


int  tv_op_chan_send(tv_core* core, tv_channel* ch,
                     tv_reg val, uint8_t status_reg);

int  tv_op_chan_recv(tv_core* core, tv_channel* ch,
                     uint8_t dest_reg, uint8_t status_reg);

void tv_op_chan_close(tv_core* core, tv_channel* ch);



void* tv_op_proc_spawn(tv_core* core, uint32_t func_idx);

void* tv_op_proc_spawn_cl(tv_core* core, tv_closure* cl);

void tv_op_proc_set_arg(struct tv_process* child, uint8_t slot, tv_reg val);

void tv_op_proc_set_arg_chan(tv_core* core, struct tv_process* child,
                             uint8_t slot, tv_channel* ch);

void tv_op_proc_set_arg_ptr(tv_core* core, struct tv_process* child,
                            uint8_t slot, void* ptr);

void* tv_op_proc_start(tv_core* core, struct tv_process* child,
                       uint8_t fire_and_forget);












void* tv_asm_struct_alloc(tv_gc* gc, tv_loaded_program* prog, uint32_t shape_id);
void* tv_asm_class_alloc(tv_gc* gc, tv_loaded_program* prog, uint32_t shape_id);
void* tv_asm_arr_alloc(tv_gc* gc, uint64_t len, uint8_t c);
int   tv_asm_arr_extend(tv_core* core, uint64_t* arr_reg_ptr, uint64_t new_len);
int   tv_asm_arr_extend_v(tv_core* core, uint64_t* arr_reg_ptr, uint64_t new_len,
                          tv_reg init);
void* tv_asm_arr_slice(tv_core* core, tv_array* src,
                       uint64_t start, uint64_t end);
int   tv_asm_arr_extend_from(tv_core* core, tv_array* dest,
                             tv_array* src, uint64_t start);
void* tv_asm_closure_alloc(tv_gc* gc, tv_loaded_program* prog,
                           uint32_t* const_base, uint16_t d);
void* tv_asm_coro_alloc(tv_gc* gc, tv_loaded_program* prog,
                        uint32_t* const_base, uint16_t d);
void* tv_asm_coro_alloc_from(tv_gc* gc, tv_loaded_program* prog,
                             tv_closure* cl);
void* tv_asm_chan_new(tv_core* core, uint64_t capacity, int mailbox);
void  tv_asm_chan_close(tv_core* core, uint8_t a);
int   tv_asm_chan_try_recv(tv_core* core, uint8_t a, uint8_t b, uint8_t c);   /* -1: a run error */
void  tv_asm_chan_try_send(tv_core* core, uint8_t a, uint8_t b, uint8_t c);
int   tv_asm_fs_ret(tv_core* core);

#endif
