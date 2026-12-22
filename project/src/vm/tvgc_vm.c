#include "typev.h"
#include "tv_malloc.h"
#include "tv_process.h"
#include "tv_share_san.h"
#include "tv_export.h"
#include "vm_asm.h"
#include "tvobj.h"

#include "tvgc_core.h"
#ifdef TVGC_VERIFY
#include "env/process_env.h"
#include "tv_thread.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#ifdef TVGC_VERIFY
static int root_mode;

static void read_root_mode(void) {
    char* e = tv_env_get("TV_PARANOID_ROOTS");
    if (e && e[0]) {
        char* end = NULL;
        long v = strtol(e, &end, 10);
        if (end == e || *end != '\0' || v < 0) {
            fprintf(stderr, "typev: TV_PARANOID_ROOTS='%s' is not a "
                            "mode number; staying off\n", e);
        } else if (v == 1 || v == 2 || v == 4) {
            root_mode = (int)v;
        }
    }
    tv_env_free(e);
}

static int paranoid_roots(void) {
    static tv_once_t once = TV_ONCE_INIT;
    tv_once(&once, read_root_mode);
    return root_mode;
}
#endif

static void* conservative_pointer(uintptr_t word) {
    return word && !(word & (TVGC_CELL_BYTES - 1)) ? (void*)word : NULL;
}

static void scan_frame(tvgc* gc, tv_regfile* rf, uint32_t base,
                       tv_loaded_function* fn, const uint8_t* bitmap,
                       int conservative_on_miss) {
    if (!fn) return;
    for (uint32_t r = 0; r <= (uint32_t)fn->max_reg; r++) {
        if (bitmap && !((bitmap[r >> 3] >> (r & 7)) & 1)) continue;
        if (!bitmap && !conservative_on_miss) continue;
        void* p = bitmap ? (void*)rf->regs[base + r].ptr
                         : conservative_pointer(rf->regs[base + r].ptr);
        if (p) tvgc_mark(gc, p);
    }
#ifdef TVGC_VERIFY
    int pr;
    if (bitmap && ((pr = paranoid_roots()) == 2 || pr == 4)) {
        for (uint32_t r = 0; r <= (uint32_t)fn->max_reg; r++) {
            if ((bitmap[r >> 3] >> (r & 7)) & 1) continue;
            void* p = conservative_pointer(rf->regs[base + r].ptr);
            if (!p) continue;
            tvgc_arena* a = tvgc_resolve(gc, p);
            if (!a) continue;
            size_t c = tvgc_cell_of(p);
            if (c < TVGC_FIRST_CELL || c >= a->bump_cell) continue;
            if (!tvgc_bm_test(tvgc_arena_block_bm(a), c)) continue;
            if (tvgc_bm_test(tvgc_arena_mark_bm(a), c)) continue;
            fprintf(stderr, "[MAPMISS] fn_base=%p reg=%u base=%u obj=%p type=%u%s\n",
                    (void*)fn->base, r, base, p,
                    (unsigned)((tv_obj_header*)p)->type,
                    pr == 4 ? " (not marked, mode 4)" : "");
            if (pr == 2) tvgc_mark(gc, p);
        }
    }
#endif
}

static const uint8_t* map_for(tv_loaded_function* fn, const uint32_t* pc) {
    if (!fn || !pc) return NULL;
    if (pc < fn->base || pc >= fn->base + fn->code_size) return NULL;
    return tv_gcmap_lookup(fn, (uint32_t)(pc - fn->base));
}

static void scan_caller_frames(tvgc* gc, tv_loaded_program* prog,
                               tv_regfile* rf, uint32_t base) {
    while (base > 0) {
        uint64_t saved_pc_val = rf->regs[base - 2].u64;
        uint8_t* meta = (uint8_t*)&rf->regs[base - 1].u64;

        uint8_t  caller_mr = meta[FRAME_META_MR];
        uint16_t caller_func;
        memcpy(&caller_func, &meta[FRAME_META_FUNC_IDX], sizeof caller_func);

        uint32_t caller_base = base - FRAME_STRIDE(caller_mr);

        if (saved_pc_val && caller_func < prog->num_functions) {
            tv_loaded_function* fn = &prog->functions[caller_func];
            const uint32_t* spc = (const uint32_t*)(uintptr_t)saved_pc_val;
            const uint8_t* bm = map_for(fn, spc - 1);
#ifdef TVGC_VERIFY
            scan_frame(gc, rf, caller_base, fn, bm, paranoid_roots() == 1);
#else
            scan_frame(gc, rf, caller_base, fn, bm, 0);
#endif
        }

        base = caller_base;
    }
}

static void mark_words(tvgc* gc, tv_regfile* rf, uint32_t lo, uint32_t hi) {
    for (uint32_t i = lo; i < hi; i++) {
        void* p = conservative_pointer(rf->regs[i].ptr);
        if (p) tvgc_mark(gc, p);
    }
}

static void scan_regfile_conservative(tvgc* gc, tv_regfile* rf,
                                      uint32_t base, uint32_t max_reg) {
    if (!rf || !rf->regs || base >= rf->capacity) return;
    uint32_t hi = base + max_reg + 1;
    if (hi > rf->capacity) hi = rf->capacity;
    for (;;) {
        mark_words(gc, rf, base, hi);
        if (base < TV_FRAME_LINK_SLOTS) return;
        const uint8_t* meta = (const uint8_t*)&rf->regs[base - 1].u64;
        uint32_t stride = FRAME_STRIDE((uint32_t)meta[FRAME_META_MR]);
        hi = base - TV_FRAME_LINK_SLOTS;
        if (stride > base) {
            mark_words(gc, rf, 0, hi);
            return;
        }
        base -= stride;
    }
}

void tvgc_vm_foreign_mark(tvgc* gc, void* obj) {
    tv_core* core = gc->core;
    if (!core || !core->owner_process) return;
    tv_process* proc = (tv_process*)core->owner_process;
    if (proc->num_foreign_refs == 0) return;
    if (!tv_foreign_ref_mark_seen(proc, obj)) tv_foreign_ref_interior_note(proc, obj);
}

void tvgc_vm_cycle_start(tvgc* gc, void* ctx) {
    (void)ctx;
    if (!gc->is_major) return;
    tv_core* core = gc->core;
    if (!core || !core->owner_process) return;
    tv_process* proc = (tv_process*)core->owner_process;
    for (uint32_t i = 0; i < proc->num_foreign_refs; i++)
        proc->foreign_refs[i].seen = 0;
    tv_foreign_ref_interior_reset(proc);
}

void tvgc_vm_mark_done(tvgc* gc, void* ctx) {
    (void)ctx;
    if (!gc->is_major) return;
    tv_core* core = gc->core;
    if (!core || !core->owner_process || !core->runtime) return;
    tv_process* proc = (tv_process*)core->owner_process;
    if (proc->num_foreign_refs == 0) return;
    tv_foreign_ref_sweep(proc, (struct tv_runtime*)core->runtime);
}

void tvgc_vm_scan_roots(tvgc* gc, void* ctx) {
    tv_core* core = ctx ? (tv_core*)ctx : gc->core;
    if (!core) return;

    if (core->G) {
        for (uint16_t i = 0; i < core->n_ptr_globals; i++) {
            uint64_t g = atomic_load_explicit(
                (_Atomic uint64_t*)&core->G[i], memory_order_relaxed);
            if (g) tvgc_mark(gc, (void*)(uintptr_t)g);
        }
    }

    if (core->owner_process) {
        tv_process* proc = (tv_process*)core->owner_process;
        tv_export_mark_roots(&proc->export_table,
                             (void (*)(void*, void*))tvgc_mark, gc);
        for (uint32_t i = 0; i < proc->num_adopted_exports; i++)
            tv_export_mark_roots(proc->adopted_exports[i],
                                 (void (*)(void*, void*))tvgc_mark, gc);
    }


    tv_regfile* rf = core->active_regfile;
    tv_loaded_program* prog = core->program;
    if (rf && prog && rf->regs) {
        uint32_t base = core->base ? (uint32_t)(core->base - rf->regs) : 0;

        tv_loaded_function* fn =
            core->current_func_idx < prog->num_functions
                ? &prog->functions[core->current_func_idx] : NULL;

#ifdef TVGC_VERIFY
        if (paranoid_roots() == 1) {
            scan_regfile_conservative(gc, rf, base,
                                      fn ? (uint32_t)fn->max_reg
                                         : (uint32_t)core->current_max_reg);
        } else
#endif
        {
            const uint8_t* bm = map_for(fn, core->gc_saved_pc);

            scan_frame(gc, rf, base, fn, bm, 1);

            scan_caller_frames(gc, prog, rf, base);
        }

        if (fn) {
            uint32_t wlo = base + FRAME_STRIDE((uint32_t)fn->max_reg);
            uint32_t whi = base + fn->framesize;
            if (whi > wlo + 256) whi = wlo + 256;
            if (whi > rf->capacity) whi = rf->capacity;
            mark_words(gc, rf, wlo, whi);
        }
    }

    if (core->base_regfile) {
        tv_regfile* crf = core->active_regfile;
        int guard = 0;
        while (crf && crf != core->base_regfile && ++guard < 4096) {
            tv_coroutine* co =
                (tv_coroutine*)((char*)crf - offsetof(tv_coroutine, regfile));
#ifdef TVGC_VERIFY
            if (((tv_obj_header*)co)->type != TV_OBJ_COROUTINE) {
                fprintf(stderr, "tvgc: continuation-chain regfile %p is not "
                        "coroutine-embedded (containerof type=%d)\n",
                        (void*)crf, ((tv_obj_header*)co)->type);
                abort();
            }
#endif
            tvgc_mark(gc, co);

            if (co->saved_caller_regfile && prog &&
                co->saved_caller_func_idx < prog->num_functions) {
                tv_loaded_function* cfn =
                    &prog->functions[co->saved_caller_func_idx];
                const uint8_t* cbm = map_for(cfn, co->saved_caller_pc
                                                  ? co->saved_caller_pc - 1 : NULL);
                scan_frame(gc, co->saved_caller_regfile,
                           co->saved_caller_base_index, cfn, cbm,
                           1);
                scan_caller_frames(gc, prog, co->saved_caller_regfile,
                                   co->saved_caller_base_index);
            }
            crf = co->saved_caller_regfile;
        }
    }

    if (core->activeCoroutine) tvgc_mark(gc, core->activeCoroutine);

    /* a serving process keeps one closure it refills per delivered body (vm_asm.c,
     * tv_closure_image_materialize): a root, whatever its registers hold meanwhile */
    tv_process* owner = (tv_process*)core->owner_process;
    if (owner && owner->resident_cl) tvgc_mark(gc, owner->resident_cl);
}

_Static_assert(TVGC_TYPE_PROC_HANDLE == TV_OBJ_PROC_HANDLE,
               "the GC's proc-handle exception must name the VM's actual type");

void tvgc_vm_traverse(tvgc* gc, void* obj) {
    tv_obj_header* h = (tv_obj_header*)obj;

    switch (h->type) {
        case TV_OBJ_STRUCT_PTR: {
            tv_struct* s = (tv_struct*)obj;
            if (!s->data) break;
            for (uint32_t i = 0; i < s->nfields; i++)
                if ((s->ptrbm[i >> 3] >> (i & 7)) & 1)
                    if (s->data[i]) tvgc_mark(gc, (void*)s->data[i]);
            break;
        }

        case TV_OBJ_ARRAY_PTR: {
            tv_array* a = (tv_array*)obj;
            if (!a->data || !a->isptr || a->esize != sizeof(void*)) break;
            void** e = (void**)a->data;
            for (uint64_t i = 0; i < a->len; i++)
                if (e[i]) tvgc_mark(gc, e[i]);
            break;
        }

        case TV_OBJ_CLASS_PTR: {
            tv_class* c = (tv_class*)obj;
            if (!c->data || !c->ptrbm || !c->foffset) break;
            for (uint32_t i = 0; i < c->nfields; i++) {
                if (!((c->ptrbm[i >> 6] >> (i & 63)) & 1ull)) continue;
                void* p = *(void**)(c->data + c->foffset[i]);
                if (p) tvgc_mark(gc, p);
            }
            break;
        }

        case TV_OBJ_CLOSURE: {
            tv_closure* cl = (tv_closure*)obj;
            if (!cl->ups) break;
            for (uint32_t i = 0; i < cl->envsize; i++) {
                if (cl->ptrf && !TV_CLOSURE_UPVAL_IS_PTR(cl->ptrf, i)) continue;
                void* p = (void*)cl->ups[i].ptr;
                if (p) tvgc_mark(gc, p);
            }
            break;
        }

        case TV_OBJ_COROUTINE: {
            tv_coroutine* co = (tv_coroutine*)obj;
            if (co->closure) tvgc_mark(gc, co->closure);

            scan_regfile_conservative(gc, &co->regfile, co->base_index,
                                      co->current_max_reg);
            if (co->state == TV_COROUTINE_RUNNING && co->saved_caller_regfile)
                scan_regfile_conservative(gc, co->saved_caller_regfile,
                                          co->saved_caller_base_index,
                                          co->saved_caller_max_reg);
            break;
        }

        case TV_OBJ_PROC_HANDLE: {
            tv_proc_wrapper* w = (tv_proc_wrapper*)obj;
            uint64_t r = atomic_load_explicit(
                (_Atomic uint64_t*)&w->result.u64, memory_order_acquire);
            if (atomic_load_explicit((_Atomic uint8_t*)&w->result_is_ptr,
                                     memory_order_relaxed) && r)
                tvgc_mark(gc, (void*)(uintptr_t)r);
            break;
        }

        default:
            break;
    }
}

size_t tvgc_vm_min_cells(int type) {
    switch (type) {
        case TV_OBJ_STRUCT:
        case TV_OBJ_STRUCT_PTR:   return tvgc_cells_for(sizeof(tv_struct));
        case TV_OBJ_ARRAY:
        case TV_OBJ_ARRAY_PTR:    return tvgc_cells_for(sizeof(tv_array));
        case TV_OBJ_CLASS:
        case TV_OBJ_CLASS_PTR:    return tvgc_cells_for(sizeof(tv_class));
        case TV_OBJ_STRING:       return tvgc_cells_for(sizeof(tv_string));
        case TV_OBJ_CLOSURE:      return tvgc_cells_for(sizeof(tv_closure));
        case TV_OBJ_UOBJ:         return tvgc_cells_for(sizeof(tv_uobj));
        case TV_OBJ_COROUTINE:    return tvgc_cells_for(sizeof(tv_coroutine));
        case TV_OBJ_PROC_HANDLE:  return tvgc_cells_for(sizeof(tv_proc_wrapper));
        default:                  return 1;
    }
}

void tvgc_vm_finalize(tvgc* gc, void* obj) {
    tv_obj_header* h = (tv_obj_header*)obj;

    /* an object with a drop hook (CLOSE_ON_DROP): its channel closes now; the object's own
     * finalisation below still runs */
    if (gc && gc->core && gc->core->runtime)
        tv_drop_hooks_fire((struct tv_runtime*)gc->core->runtime, obj);

    switch (h->type) {
        case TV_OBJ_ARRAY:
        case TV_OBJ_ARRAY_PTR: {
            tv_array* a = (tv_array*)obj;

            if (a->ext_flags & (TV_ARRAY_EXT_BUFRING | TV_ARRAY_EXT_PACKET)) {
                if (a->ext_flags & TV_ARRAY_EXT_BUFRING) {
                    if (gc && gc->bufring_return) gc->bufring_return(gc, a);
                } else tv_array_packet_release(gc, a);
            } else if (a->data && !tv_array_data_is_embedded(a)) {
                if (gc) tv_arr_data_free(gc, a->data, (size_t)tv_array_real_cap(a) * a->esize);
                else    TV_FREE(a->data);
            }
            a->data = NULL;

            TV_FREE(a->nullbm);
            a->nullbm = NULL;
            break;
        }

        case TV_OBJ_COROUTINE: {
            tv_coroutine* co = (tv_coroutine*)obj;
            tv_regfile_free(&co->regfile);
            break;
        }

        case TV_OBJ_UOBJ: {
            tv_uobj* u = (tv_uobj*)obj;
            if (u->dealloc && u->ptr) u->dealloc((void*)u->ptr);
            u->ptr = 0;
            u->dealloc = NULL;
            break;
        }

        case TV_OBJ_PROC_HANDLE: {
            tv_proc_wrapper* w = (tv_proc_wrapper*)obj;
            if (w->error_msg) { TV_FREE(w->error_msg); w->error_msg = NULL; }
            if (w->guard_gift) tv_guard_handle_gone(w);

            if (atomic_exchange_explicit(&w->pid_ref_held, 0,
                                         memory_order_acq_rel)) {
                if (gc && gc->core && gc->core->runtime)
                    tv_pid_ref_dec((struct tv_runtime*)gc->core->runtime, w->pid);
            }
            break;
        }

        default:
            break;
    }
}


