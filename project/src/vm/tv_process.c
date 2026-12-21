
#include "env/process_env.h"
#include "tv_compat.h"
#include "vm_asm.h"
#include "tv_runtime.h"
#include "tv_malloc.h"
#include "tv_kill.h"
#include "tv_io_platform.h"
#include "tvgc.h"
#include "tvgc_core.h"
#include "tv_utf8.h"
#ifdef TV_PG_TRACE
#include "tv_time.h"
#endif
#include "tcffi/tvffi.h"
#include "tv_debug.h"
void tvgc_vm_finalize(tv_gc* gc, void* obj);
#include "tv_await_trace.h"
#include "tv_chaos.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#define TV_RET_ADDR() ((uintptr_t)_ReturnAddress())
#else
#define TV_RET_ADDR() ((uintptr_t)__builtin_return_address(0))
#endif

static _Atomic int tv_pid_sat_hit = 0;
static void tv_pid_sat_record(int kind, uint32_t pid, uint32_t actor,
                              uint32_t gen, uintptr_t ra) {
    if (atomic_exchange(&tv_pid_sat_hit, 1) == 0)
        fprintf(stderr,
                "[SAT] %s dec-at-0 averted: pid=%u actor=%u gen=%u ra=%p\n",
                kind == 1 ? "refcount" : "chain_refcount",
                pid, actor, gen, (void*)ra);
}

#ifdef TVGC_VERIFY
static _Atomic uint64_t tv_p10_skipped_clears = 0;

static int tv_verify_teardown_on(void) {
    static _Atomic int cached = -1;
    int on = atomic_load_explicit(&cached, memory_order_relaxed);
    if (on < 0) {
        on = tv_env_has("TV_VERIFY_TEARDOWN");
        atomic_store_explicit(&cached, on, memory_order_relaxed);
    }
    return on;
}

static void tv_verify_exports_empty(tv_process* proc, const char* site) {
    if (!tv_verify_teardown_on()) return;
    uint32_t own = tv_export_live_count(&proc->export_table);
    uint32_t adopted = 0;
    for (uint32_t i = 0; i < proc->num_adopted_exports; i++)
        if (proc->adopted_exports[i])
            adopted += tv_export_live_count(proc->adopted_exports[i]);
    if (own || adopted) {
        fprintf(stderr,
            "TVV: %s destroys arenas with live exports "
            "(pid=%u own=%u adopted_live=%u adopted_tables=%u)\n",
            site, proc->pid, own, adopted, proc->num_adopted_exports);
        abort();
    }
}
#endif

static void hc_detach_export_tables(tv_process* proc,
                                     tv_pending_adopt_data* pdata);

static int tv_process_exports_all_empty(tv_process* proc) {
    if (!tv_export_table_is_empty(&proc->export_table)) return 0;
    for (uint32_t i = 0; i < proc->num_adopted_exports; i++)
        if (proc->adopted_exports[i] &&
            !tv_export_table_is_empty(proc->adopted_exports[i]))
            return 0;
    return 1;
}

static void tv_runtime_park_orphan(tv_runtime* rt, tv_pending_adopt_data* pd) {
    tv_pending_adopt_data* head = atomic_load_explicit(
        &rt->orphan_parked, memory_order_relaxed);
    do {
        pd->next = head;
    } while (!atomic_compare_exchange_weak_explicit(
        &rt->orphan_parked, &head, pd,
        memory_order_release, memory_order_relaxed));
}

static void tv_pg_reclaim_chain(tv_runtime* rt, tv_pending_adopt_data* chain) {
    while (chain) {
        tv_pending_adopt_data* next = chain->next;
        if (rt && (chain->adopted_export_tables_count > 0
                   || chain->pkg.imm_count > 0))
            tv_runtime_park_orphan(rt, chain);
        else
            tv_pg_destroy_adopt_package(chain, rt);
        chain = next;
    }
}


tv_process* tv_process_create(tv_runtime* rt, tv_process* parent,
                               uint32_t func_idx) {
    struct tv_worker* w = parent ? parent->core.current_worker : NULL;
    tv_process* proc = tv_worker_cache_pop(w);
    int from_cache = (proc != NULL);

#ifdef TV_PROC_STATS
    if (w) {
        if (from_cache) w->proc_cache_hit++;
        else            w->proc_cache_miss++;
    }
#endif

    if (!from_cache) {
        _Static_assert(offsetof(tv_process, core) <= TV_CORE_RESIDUE,
                       "core must be reachable at residue 1536");
        _Static_assert((TV_CORE_RESIDUE - offsetof(tv_process, core)) % _Alignof(tv_process) == 0,
                       "slab placement must preserve tv_process alignment");
        _Static_assert(TV_CORE_RESIDUE - offsetof(tv_process, core) + sizeof(tv_process)
                       <= TV_REGFILE_RESIDUE,
                       "tv_process must end before the regfile window");
        _Static_assert((TV_PROC_REGFILE_SLOTS + TV_STACK_EXTRA) * sizeof(tv_reg)
                       <= TV_PROC_SLAB_BYTES - TV_REGFILE_RESIDUE - (TV_PROC_SLAB_COLOURS - 1) * 64u,
                       "initial regfile must fit the slab window at every colour");
        _Static_assert(TV_PROC_SLAB_OFF + (TV_PROC_SLAB_COLOURS - 1) * 64u + sizeof(tv_process) <= 4096u,
                       "the process must stay in the slab's first page at every colour");
        void* slab = TV_ALIGNED_ALLOC(4096, TV_PROC_SLAB_BYTES);
        if (!slab) {
            fprintf(stderr, "FATAL: tv_process_create: slab alloc failed\n");
            abort();
        }
        proc = (tv_process*)((char*)slab + TV_PROC_SLAB_OFF + TV_PROC_SLAB_COLOUR(slab));
    }

#if TV_IO_HAS_URING
    atomic_store_explicit(&proc->io_queued, 0, memory_order_relaxed);
    proc->io_defer_next = NULL;
    proc->io_queue_worker = NULL;
#endif
    proc->inline_seq = 0;          /* a worker's drain_seq is never 0: the first wake runs inline */
    if (!from_cache) { proc->guard_roots = NULL; proc->guard_roots_cap = 0; }
    proc->guard_nroots = 0;
    proc->guard_reader = 0;
    proc->guard_bare = 0;
    proc->guard_plain = 0;
    proc->guard_inplace_of = NULL;
    if (!from_cache) { proc->guard_kids = NULL; proc->guard_kids_cap = 0; }
    proc->guard_nkids = 0;
    atomic_store_explicit(&proc->guard_dying, 0, memory_order_relaxed);
    proc->guard_nrecent = 0;
    proc->guard_open_key[0] = proc->guard_open_key[1] = 0;
    proc->inline_select_ctx.armed = 0;   /* no select yet: the slab is not zeroed (tv_select_abandon) */
    proc->inline_select_ctx.token = NULL;
    proc->inline_select_ctx.cases = NULL;
    proc->inline_select_ctx.num_cases = 0;
    proc->pid = tv_pid_table_alloc_w(&rt->pid_table, proc, w);
    if (TV_UNLIKELY(proc->pid == TV_PID_NONE)) {
        /* No parent reference or heap initialization yet. A cache pop
         * always leaves room on this worker to return the same slab. */
        if (from_cache) tv_worker_cache_push(w, proc);
        else TV_FREE(TV_PROC_SLAB_BASE(proc));
        return NULL;
    }
    TV_DBG_HOT("[DBG][proc] create pid=%u parent_pid=%u func=%u from_cache=%d\n",
            proc->pid, parent ? parent->pid : 0, func_idx, from_cache);

    tv_loaded_function* fn = &rt->program->functions[func_idx];
    uint16_t num_globals = rt->program->num_globals;

    int is_root = (parent == NULL);

    if (from_cache) {
        tv_core_reinit_cached(&proc->core, rt->program);
        proc->core.owner_process = (struct tv_process*)proc;
        proc->core.runtime = (struct tv_runtime*)rt;
        proc->core.scheduler = (struct tv_scheduler*)&rt->scheduler;
        proc->core.gc->core = &proc->core;

        proc->core.code = (tv_instruction*)fn->base;
        proc->core.const_base = TV_FN_KBASE(proc->core.program, fn);

        {
            uint32_t need = fn->framesize > (uint32_t)fn->max_reg + 1u ? fn->framesize : (uint32_t)fn->max_reg + 1u;
            if (TV_UNLIKELY(need > proc->regfile.capacity)
                    && tv_regfile_grow(&proc->regfile, need) != 0) {
                fprintf(stderr, "FATAL: tv_process_create: register file for the entry frame\n");
                abort();
            }
        }
        proc->core.active_regfile   = &proc->regfile;
        proc->core.base_regfile     = &proc->regfile;
        proc->core.bnt_null_bits_cache = proc->regfile.null_bits;
        proc->core.current_max_reg  = fn->max_reg;
        proc->core.current_func_idx = (uint16_t)func_idx;
        proc->spawn_func_idx        = (uint16_t)func_idx;
        proc->core.base             = proc->regfile.regs;

        if (is_root) {
            proc->core.num_globals = num_globals;
            proc->core.n_ptr_globals = rt->program->n_ptr_globals;
            if (num_globals > 0) {
                size_t total_g = num_globals * sizeof(uint64_t);
                if (proc->cached_globals_size == total_g) {
                    memset(proc->core.G, 0, total_g);
                } else {
                    if (proc->core.G != rt->shared_G) TV_FREE(proc->core.G);
                    proc->core.G = TV_CALLOC(num_globals, sizeof(uint64_t));
                    if (!proc->core.G) abort();
                    proc->cached_globals_size = total_g;
                }
            } else {
                if (proc->core.G) {
                    if (proc->core.G != rt->shared_G) TV_FREE(proc->core.G);
                    proc->core.G = NULL;
                    proc->cached_globals_size = 0;
                }
            }
        } else {
            if (proc->cached_globals_size > 0) {
                if (proc->core.G != rt->shared_G) TV_FREE(proc->core.G);
                proc->core.G = NULL;
                proc->cached_globals_size = 0;
            }
        }


        proc->regfile.open_upvalues = NULL;
        if (proc->regfile.null_bits) {
            memset(proc->regfile.null_bits, 0,
                   TV_NB_WORDS(proc->regfile.capacity + TV_STACK_EXTRA) * sizeof(uint64_t));
        }
    } else {
        tv_core_init_embedded(&proc->core, rt->program);
        proc->core.owner_process = (struct tv_process*)proc;
        proc->core.runtime = (struct tv_runtime*)rt;
        proc->core.scheduler = (struct tv_scheduler*)&rt->scheduler;

        proc->core.gc = tv_gc_init();
        if (!proc->core.gc) {
            fprintf(stderr, "FATAL: tv_process_create: tv_gc_init failed\n");
            abort();
        }
        proc->core.gc->core = &proc->core;
        tv_io_set_bufring_gc_callback(proc->core.gc);

        proc->core.code = (tv_instruction*)fn->base;
        proc->core.const_base = TV_FN_KBASE(proc->core.program, fn);

        tv_regfile_init_prealloc(&proc->regfile, TV_PROC_REGFILE_SLOTS,
                                 rt->program->has_bnt,
                                 (tv_reg*)((char*)TV_PROC_SLAB_BASE(proc) + TV_REGFILE_RESIDUE
                                           + TV_PROC_SLAB_COLOUR(TV_PROC_SLAB_BASE(proc))));

        {
            uint32_t need = fn->framesize > (uint32_t)fn->max_reg + 1u ? fn->framesize : (uint32_t)fn->max_reg + 1u;
            if (TV_UNLIKELY(need > proc->regfile.capacity)
                    && tv_regfile_grow(&proc->regfile, need) != 0) {
                fprintf(stderr, "FATAL: tv_process_create: register file for the entry frame\n");
                abort();
            }
        }
        proc->core.active_regfile   = &proc->regfile;
        proc->core.base_regfile     = &proc->regfile;
        proc->core.bnt_null_bits_cache = proc->regfile.null_bits;
        proc->core.current_max_reg  = fn->max_reg;
        proc->core.current_func_idx = (uint16_t)func_idx;
        proc->spawn_func_idx        = (uint16_t)func_idx;
        proc->core.base             = proc->regfile.regs;

        if (is_root) {
            proc->core.num_globals = num_globals;
            proc->core.n_ptr_globals = rt->program->n_ptr_globals;
            if (num_globals > 0) {
                proc->core.G = TV_CALLOC(num_globals, sizeof(uint64_t));
                if (!proc->core.G) abort();
                proc->cached_globals_size = num_globals * sizeof(uint64_t);
            } else {
                proc->core.G = NULL;
                proc->cached_globals_size = 0;
            }
        } else {
            proc->core.G = NULL;
            proc->cached_globals_size = 0;
        }

        tv_mutex_init(&proc->notify_mutex);
    }

    proc->features = 0;
    proc->parent = parent;
    atomic_store_explicit(&proc->child_refcount, 0, memory_order_relaxed);
    tv_ps_store(&proc->packed_state, tv_ps_make(TV_PROC_READY, 0, 0, 0, 0));

    proc->wrapper = NULL;
    proc->await_next = NULL;
    atomic_store_explicit(&proc->await_on, NULL, memory_order_relaxed);
    proc->sched_next = NULL;
    proc->result.u64 = 0;
    proc->result_is_ptr = 0;
    proc->result_is_null = 0;
    atomic_store_explicit(&proc->exit_status, 0, memory_order_relaxed);
    proc->from_main_steal = 0;
    proc->placed_by_load = 0;
    proc->accepting = 0;
    proc->has_chan_arg = 0;
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    proc->foreign_ref_scan_work = 0;
#endif
    proc->fr_interior_n = 0;
    proc->fr_retain_all = 0;

#ifdef TV_SCHED_INSTRUMENT
    proc->si_enqueue_ts = 0;
    proc->si_dispatch_ts = 0;
    proc->si_total_run_ns = 0;
    proc->si_channel_ops = 0;
    proc->si_schedule_count = 0;
    proc->si_last_worker_id = 0;
    proc->si_was_stolen = 0;
    proc->si_stolen_from_worker = 0;
    proc->si_steal_outcome_logged = 0;
#endif

    tv_export_table_init_lazy(&proc->export_table);
    if (from_cache) {
        proc->num_foreign_refs = 0;
        proc->cap_foreign_refs = 0;
        proc->foreign_ref_index = NULL;
        proc->adopted_exports = NULL;
        proc->num_adopted_exports = 0;
        proc->cap_adopted_exports = 0;
        proc->notify_head = NULL;
        proc->notify_delivered = 0;
        proc->inline_chan_ref_count = 0;
        atomic_store_explicit(&proc->blocked_channel, (tv_channel*)NULL,
                              memory_order_relaxed);
        atomic_store_explicit(&proc->blocked_queue, (tv_wait_queue*)NULL,
                              memory_order_relaxed);
    } else {
        proc->adopted_exports = NULL;
        proc->num_adopted_exports = 0;
        proc->cap_adopted_exports = 0;
        proc->foreign_refs = NULL;
        proc->num_foreign_refs = 0;
        proc->cap_foreign_refs = 0;
        proc->foreign_ref_index = NULL;
        proc->inline_chan_ref_count = 0;
        proc->chan_refs = NULL;
        proc->notify_head = NULL;
        proc->notify_delivered = 0;
        atomic_store_explicit(&proc->blocked_channel, (tv_channel*)NULL,
                              memory_order_relaxed);
        atomic_store_explicit(&proc->blocked_queue, (tv_wait_queue*)NULL,
                              memory_order_relaxed);
    }

    proc->error_code = TV_ERR_NONE;
    proc->error_msg = NULL;
    proc->error_msg_len = 0;

    proc->current_worker_id = parent ? parent->current_worker_id : 0;
    proc->main_thread_affinity = 0;
    proc->serve = 0;
    proc->in_body = 0;
    proc->serve_parked = 0;                       /* a reused struct: its last owner may have ended asleep in SERVE */
    proc->resident_cap = 0;
    proc->resident_cl = NULL;
    proc->img_scratch = NULL;
    atomic_store_explicit(&proc->owned_mb, (tv_channel*)NULL, memory_order_relaxed);
    proc->serve_tok = 0;
    atomic_store_explicit(&proc->ask_done, 0, memory_order_relaxed);
    atomic_store_explicit(&proc->ask_held, 0, memory_order_relaxed);

    if (!is_root) {
        if (!rt->shared_G && parent && parent->core.G) {
            int pinned = 0;
            for (uint16_t i = 0; i < parent->core.n_ptr_globals; i++) {
                if (parent->core.G[i] &&
                    !tvgc_note_immortal(parent->core.gc,
                                        (void*)(uintptr_t)parent->core.G[i])) {
                    tv_pid_table_forget(&rt->pid_table, proc);
                    tv_process_finalize_struct(rt, NULL, proc, NULL);
                    return NULL;
                }
                if (parent->core.G[i]) pinned = 1;
            }
            if (pinned) parent->features |= TV_FEAT_PUBLISHED_GLOBAL;
            rt->shared_G = parent->core.G;
            rt->shared_n_ptr_globals = parent->core.n_ptr_globals;
            parent->cached_globals_size = 0;
        }
        proc->core.num_globals = num_globals;
        proc->core.n_ptr_globals = rt->shared_n_ptr_globals;
        proc->core.G = rt->shared_G;
    }

    if (parent) {
        atomic_fetch_add_explicit(&parent->child_refcount, 1,
                                  memory_order_relaxed);
    }

    TV_STAT_INC(rt, processes_spawned);
    return proc;
}

tv_process* tv_process_create_from_base(tv_runtime* rt, tv_process* parent,
                                         uint16_t func_index) {
    return tv_process_create(rt, parent, func_index);
}



void tv_proc_chan_add(tv_process* proc, tv_channel* ch) {
    proc->features |= TV_FEAT_HAS_CHAN_REFS;
    if (proc->inline_chan_ref_count < TV_INLINE_CHAN_REFS) {
        proc->inline_chan_refs[proc->inline_chan_ref_count].channel = ch;
        proc->inline_chan_refs[proc->inline_chan_ref_count].next = NULL;
        proc->inline_chan_ref_count++;
        return;
    }
    tv_proc_chan_ref* ref = TV_MALLOC(sizeof(tv_proc_chan_ref));
    if (!ref) {
        fprintf(stderr, "FATAL: tv_proc_chan_add: malloc failed\n");
        abort();
    }
    ref->channel = ch;
    ref->next = proc->chan_refs;
    proc->chan_refs = ref;
}



void tv_proc_chan_release_all(tv_process* proc, tv_runtime* rt) {
    for (uint8_t i = 0; i < proc->inline_chan_ref_count; i++) {
        tv_channel_release(proc->inline_chan_refs[i].channel, rt);
    }
    proc->inline_chan_ref_count = 0;
    tv_proc_chan_ref* ref = proc->chan_refs;
    while (ref) {
        tv_proc_chan_ref* next = ref->next;
        tv_channel_release(ref->channel, rt);
        TV_FREE(ref);
        ref = next;
    }
    proc->chan_refs = NULL;
}

void tv_proc_chan_detach(tv_process* proc, tv_proc_chan_ref** into) {
    for (uint8_t i = 0; i < proc->inline_chan_ref_count; i++) {
        tv_proc_chan_ref* ref = TV_MALLOC(sizeof(tv_proc_chan_ref));
        if (!ref) {
            fprintf(stderr, "FATAL: tv_proc_chan_detach: malloc failed\n");
            abort();
        }
        ref->channel = proc->inline_chan_refs[i].channel;
        ref->next = *into;
        *into = ref;
    }
    proc->inline_chan_ref_count = 0;
    if (proc->chan_refs) {
        tv_proc_chan_ref* tail = proc->chan_refs;
        while (tail->next) tail = tail->next;
        tail->next = *into;
        *into = proc->chan_refs;
        proc->chan_refs = NULL;
    }
}

void tv_proc_chan_take(tv_process* proc, tv_proc_chan_ref* list) {
    if (!list) return;
    proc->features |= TV_FEAT_HAS_CHAN_REFS;
    tv_proc_chan_ref* tail = list;
    while (tail->next) tail = tail->next;
    tail->next = proc->chan_refs;
    proc->chan_refs = list;
}

void tv_chan_refs_release(tv_proc_chan_ref* list, tv_runtime* rt) {
    while (list) {
        tv_proc_chan_ref* next = list->next;
        tv_channel_release(list->channel, rt);
        TV_FREE(list);
        list = next;
    }
}


static void tv_proc_chan_unlink_wait_nodes(tv_process* proc, tv_runtime* rt) {
    tv_channel* ch = atomic_load_explicit(&proc->blocked_channel,
                                          memory_order_relaxed);
    if (!ch) return;
    chan_lock(ch);
    if (atomic_load_explicit(&proc->blocked_channel, memory_order_relaxed)
            == ch) {
        uint32_t g_pid = proc->pid;
        tv_wait_queue* q = atomic_load_explicit(&proc->blocked_queue,
                                                memory_order_relaxed);
        wq_remove_node(q, &proc->inline_wait_node, rt);
        atomic_store_explicit(&proc->blocked_channel, (tv_channel*)NULL,
                              memory_order_relaxed);
        atomic_store_explicit(&proc->blocked_queue, (tv_wait_queue*)NULL,
                              memory_order_relaxed);
        chan_unlock(ch);
        tv_pid_ref_dec(rt, g_pid);
        return;
    }
    chan_unlock(ch);
}


/* The process's own export table. Holders of its exports clear entries in it when they die
 * (tv_foreign_ref_cleanup_on_death) while holding a pid reference on this process, so it is
 * freed with the struct (tv_process_finalize_struct), once the last reference is gone, and not
 * by the destroy. */
static void free_export_table(tv_process* proc) {
    if (proc->export_table.control != NULL) {
        tv_export_table_destroy(&proc->export_table);
    }
}

/* What a process owns outright, apart from its export table: its foreign-reference array and
 * index, the export tables it adopted from dead children, and its error message. Every free
 * nulls what it freed, so the second caller finds nothing. */
static void free_owned_but_exports(tv_process* proc) {
    if (proc->img_scratch) {
        TV_FREE(proc->img_scratch);
        proc->img_scratch = NULL;
    }
    if (proc->foreign_refs) {
        for (uint32_t i = 0; i < proc->num_foreign_refs; i++)
            tv_export_control_release(proc->foreign_refs[i].export_control);
        proc->num_foreign_refs = 0;
        TV_FREE(proc->foreign_refs);
        proc->foreign_refs = NULL;
    }
    tv_foreign_ref_index_free(proc);

    if (proc->adopted_exports) {
        for (uint32_t i = 0; i < proc->num_adopted_exports; i++) {
            tv_export_table_destroy(proc->adopted_exports[i]);
            TV_FREE(proc->adopted_exports[i]);
        }
        TV_FREE(proc->adopted_exports);
        proc->adopted_exports = NULL;
        proc->num_adopted_exports = 0;
    }

    if (proc->error_msg) {
        TV_FREE(proc->error_msg);
        proc->error_msg = NULL;
        proc->error_msg_len = 0;
    }
}

/* Everything a process owns outright, its export table too: for the teardown sweep, which
 * finalizes a process without a destroy (parked, or deferred behind a reference nobody
 * released). */
void tv_process_free_owned(tv_process* proc) {
    free_owned_but_exports(proc);
    free_export_table(proc);
}

static void tv_pid_entry_recycle_w(tv_pid_table* table, uint32_t pid,
                                   uint32_t expected_gen, struct tv_worker* worker);

enum { TV_PIN_OPEN = 1, TV_PIN_READER = 2 };

static void tv_pid_close_pins(tv_pid_entry* e) {
    uint32_t old = atomic_fetch_and_explicit(&e->pin_gate, ~TV_PIN_OPEN,
                                              memory_order_acq_rel);
    if (old >= TV_PIN_READER)
        while (atomic_load_explicit(&e->pin_gate, memory_order_acquire))
            tv_cpu_pause();
}

void tv_process_destroy(tv_runtime* rt, struct tv_worker* worker,
                         tv_process* proc) {
    TV_DBG_HOT("[DBG][proc] destroy pid=%u worker=%p\n", proc->pid, (void*)worker);
#ifdef TV_DEBUG_DESTROY_CLAIM
    if (worker && !ps_destroy_claimed(tv_ps_load(&proc->packed_state))) {
        fprintf(stderr,
                "FATAL: tv_process_destroy pid=%u: destroy_claimed=0 — "
                "caller bypassed claim-CAS gate\n", proc->pid);
        abort();
    }
#endif
    TV_STAT_INC(rt, processes_destroyed);
    if (tv_guard_on) { tv_guard_ended_set(proc->guard_generation, tv_guard_identity(proc).slot); if (TV_UNLIKELY(proc->guard_nrecent)) tv_guard_recent_flush(proc); }


    if (atomic_load_explicit(&proc->blocked_channel, memory_order_relaxed))
        tv_proc_chan_unlink_wait_nodes(proc, rt);

    if ((proc->features & TV_FEAT_HAS_CHAN_REFS)
        && !(proc->core.gc && (proc->core.gc->arena_count > 0 || proc->core.gc->huge.count > 0)))
        tv_proc_chan_release_all(proc, rt);

    free_owned_but_exports(proc);

    tv_notify_abandon_all(proc, rt);

    const uint32_t pid = proc->pid;
    const uint32_t pid_gen = proc->pid_gen;
    int matched_entry = 0;
    if (rt && pid < rt->pid_table.capacity) {
        tv_pid_table* table = &rt->pid_table;
        tv_pid_entry* e = &table->entries[pid];
        int defer = 0;
        if (atomic_load_explicit(&e->alloc_gen, memory_order_acquire)
                == pid_gen) {
            matched_entry = 1;
            tv_process* cur = atomic_load_explicit(&e->proc,
                                                   memory_order_relaxed);
            if (cur && cur != proc) {
                fprintf(stderr, "FATAL: tv_process_destroy pid=%u: pid entry "
                                "lost while the destroyer runs\n", proc->pid);
                abort();
            }
            tv_pid_close_pins(e);
            atomic_store_explicit(&e->pending_destroy_proc, proc,
                                  memory_order_seq_cst);
            uint32_t pins;
            if (cur == proc) {
                atomic_store_explicit(&e->proc, (tv_process*)NULL,
                                      memory_order_seq_cst);
                /* the struct's own pin goes; whoever drops the last one after it finalizes */
                pins = atomic_fetch_sub_explicit(&e->refcount, 1, memory_order_seq_cst) - 1;
            } else {
                pins = atomic_load_explicit(&e->refcount, memory_order_seq_cst);
            }
            if (pins != 0
                    || atomic_exchange_explicit(&e->pending_destroy_proc,
                           (tv_process*)NULL, memory_order_seq_cst) != proc)
                defer = 1;
        }
        if (defer) return;
    }

    tv_process_finalize_struct(rt, worker, proc, NULL);
    /* Finalization can free proc or trigger another recycle opportunity. Use
       only the saved identity, checked against the entry's generation before reuse. */
    if (matched_entry)
        tv_pid_entry_recycle_w(&rt->pid_table, pid, pid_gen, worker);
}

void tv_process_finalize_struct(tv_runtime* rt, struct tv_worker* worker,
                                 tv_process* proc, void* root_frame) {
#if TV_IO_HAS_URING
    if (rt && proc->io_queue_worker
            && atomic_load_explicit(&proc->io_queued, memory_order_acquire) > 0) {
        tv_io_backend* io = &proc->io_queue_worker->io;
        struct tv_process* head;
        do {
            head = atomic_load_explicit(&io->deferred_free, memory_order_relaxed);
            proc->io_defer_next = head;
        } while (!atomic_compare_exchange_weak_explicit(&io->deferred_free, &head, proc,
                                                        memory_order_release, memory_order_relaxed));
        tv_worker_wake(proc->io_queue_worker);
        return;
    }
#endif
    if (!rt) tv_process_free_owned(proc);
    free_export_table(proc);                      /* no holder's pid reference is left */
    {
        tv_pending_adopt_data* adq = atomic_exchange_explicit(
            &proc->core.adoption_queue, NULL, memory_order_acquire);
        if (TV_UNLIKELY(adq != NULL)) tv_pg_reclaim_chain(rt, adq);
    }

    if (rt && proc->core.gc
        && (proc->features & TV_FEAT_PUBLISHED_GLOBAL)
        && (proc->core.gc->arena_count > 0 || proc->core.gc->huge.count > 0)) {
        tv_pending_adopt_data* pd = tv_pg_detach_for_adoption(proc->core.gc);
        tv_proc_chan_detach(proc, &pd->chan_refs);
        tv_runtime_park_orphan(rt, pd);
    }
    if (proc->features & TV_FEAT_HAS_CHAN_REFS)
        tv_proc_chan_release_all(proc, rt);
    if (worker && proc->core.gc) {
        if (!tv_gc_untouched(proc->core.gc)) tv_gc_reset(proc->core.gc);
        if (tv_worker_cache_push(worker, proc)) {
            return;
        }
    }

    tv_regfile_free(&proc->regfile);
    (void)root_frame;
    if (proc->cached_globals_size > 0)
        TV_FREE(proc->core.G);
    tv_mutex_destroy(&proc->notify_mutex);
    tv_gc_destroy(proc->core.gc);
    free(proc->guard_roots);
    free(proc->guard_kids);
    TV_FREE(proc->core.catbuf.b);
    TV_FREE(TV_PROC_SLAB_BASE(proc));
}


enum { TV_GUARD_PAD_WORDS = 32 };

void tv_pid_table_init(tv_pid_table* table, uint32_t capacity) {
    if (capacity > (TV_CHILD_DEAD >> 1)) {
        fprintf(stderr, "FATAL: tv_pid_table_init: capacity %u reaches the child count's dead bit\n",
                capacity);
        abort();
    }
    table->guard_ended = TV_CALLOC((size_t)capacity + TV_GUARD_PAD_WORDS, sizeof *table->guard_ended);
    table->entries = TV_CALLOC(capacity, sizeof(tv_pid_entry));
    if (!table->guard_ended || !table->entries) {
        fprintf(stderr, "FATAL: tv_pid_table_init: calloc failed\n");
        abort();
    }
    table->guard_ended += TV_GUARD_PAD_WORDS;
    table->capacity = capacity;
    atomic_store(&table->next_pid, 0);
#ifdef TV_TEST_PUBLIC_PID_START
    table->public_base = TV_TEST_PUBLIC_PID_START;
#else
    table->public_base = 0;
#endif
    uint64_t count = TV_PUBLIC_PID_LIMIT - table->public_base;
    table->public_rows = capacity ? count / capacity : 0;
    table->public_tail = capacity ? count % capacity : 0;
    table->free_list = NULL;
    atomic_store(&table->free_head, 0);
    atomic_store(&table->free_count, 0);
    table->free_capacity = capacity;
    tv_mutex_init(&table->free_lock);

}

void tv_pid_table_forget(tv_pid_table* table, tv_process* proc) {
    if (!table || !table->entries || !proc) return;
    if (proc->pid >= table->capacity) return;
    tv_process* cur = atomic_load_explicit(&table->entries[proc->pid].proc,
                                            memory_order_relaxed);
    if (cur == proc) {
        tv_pid_close_pins(&table->entries[proc->pid]);
        atomic_store_explicit(&table->entries[proc->pid].proc,
                              (tv_process*)NULL, memory_order_relaxed);
        atomic_fetch_sub_explicit(&table->entries[proc->pid].refcount, 1,   /* the struct's own pin */
                                  memory_order_seq_cst);
    }
}

/* Both PID entries and their smaller guard end stamps are written on
 * exit. Spread successive allocations by 16 slots (128 bytes of stamps)
 * to reduce false sharing when workers reuse their first few slots.
 * Transpose each full 16x16 block. Leave a partial tail in order.
 * Teardown maps the same fresh indices. Recycled slots skip this step. */
static inline uint32_t pid_fresh_slot(const tv_pid_table* table, uint32_t i) {
    if ((i | 255u) >= table->capacity) return i;
    return (i & ~255u) | ((i & 15u) << 4) | ((i >> 4) & 15u);
}

void tv_pid_table_destroy(tv_pid_table* table) {
#ifdef TVGC_VERIFY
    if (tv_verify_teardown_on() && table->entries) {
        uint64_t skipped = atomic_load_explicit(&tv_p10_skipped_clears,
                                                memory_order_relaxed);
        if (skipped)
            fprintf(stderr, "TVV: %llu dead-owner export clears skipped "
                    "(retention until adopter death — P10 Part A residual)\n",
                    (unsigned long long)skipped);
        for (uint32_t i = 0; i < table->capacity; i++) {
            uint32_t rc = atomic_load_explicit(&table->entries[i].refcount,
                                               memory_order_relaxed);
            if (rc && atomic_load_explicit(&table->entries[i].proc, memory_order_relaxed)) rc--;   /* its own pin */
            if (rc != 0) {
                fprintf(stderr,
                    "TVV: pid %u refcount=%u at pid-table destroy "
                    "(foreign-ref accounting imbalance)\n", i, rc);
                abort();
            }
        }
    }
#endif
    if (table->entries) {
        uint32_t used = atomic_load_explicit(&table->next_pid, memory_order_relaxed);
        if (used > table->capacity) used = table->capacity;
        for (uint32_t i = 0; i < used; i++) {
            uint32_t pid = pid_fresh_slot(table, i);
            tv_process* pending = atomic_exchange_explicit(
                &table->entries[pid].pending_destroy_proc, (tv_process*)NULL,
                memory_order_acquire);
            if (pending)
                tv_process_finalize_struct(NULL, NULL, pending, NULL);
            tv_process* live = atomic_exchange_explicit(
                &table->entries[pid].proc, (tv_process*)NULL,
                memory_order_acquire);
            if (live)
                tv_process_finalize_struct(NULL, NULL, live, NULL);
        }
    }
    tv_guard_detach(table->guard_ended, table->capacity);
    if (table->guard_ended) TV_FREE(table->guard_ended - TV_GUARD_PAD_WORDS);
    table->guard_ended = NULL;
    TV_FREE(table->entries);
    TV_FREE(table->free_list);
    tv_mutex_destroy(&table->free_lock);
    table->entries = NULL;
    table->free_list = NULL;
}

/* Only after 2^34 lives in the same slot at the default capacity.
 * Claim a number from another slot without touching its process, pins
 * or completion word. A concurrent allocator there skips the claimed
 * generation. Spread hot slots over different donors. Since cursors
 * only advance, one unsuccessful pass proves exhaustion. */
__attribute__((cold, noinline))
static uint64_t borrow_pid(tv_pid_table* table, uint32_t pid) {
    /* Only the allocator holding pid reads or writes its hint. Borrowers
     * touch only the donor's atomic counter. The hint survives recycling,
     * and still has to win the same claim as a freshly found candidate. */
    uint8_t* hint = table->entries[pid].donor_hint;
    uint32_t saved = hint[0] | ((uint32_t)hint[1] << 8) | ((uint32_t)hint[2] << 16);
    uint32_t slot = saved ? saved - 1 : (pid * 2654435761u + 1u) % table->capacity;
    for (uint32_t left = table->capacity; left; --left) {
        _Atomic uint64_t* word = &table->entries[slot].guard_generation;
        uint64_t g = atomic_load_explicit(word, memory_order_relaxed);
        uint64_t limit = table->public_rows + (slot < table->public_tail);
        while (g < limit) {
            if (atomic_compare_exchange_weak_explicit(word, &g, g + 1,
                    memory_order_relaxed, memory_order_relaxed)) {
                /* Larger custom tables can always fall back to scanning. */
                if (saved != slot + 1 && slot < 0xffffffu) {
                    hint[0] = (uint8_t)(slot + 1);
                    hint[1] = (uint8_t)((slot + 1) >> 8);
                    hint[2] = (uint8_t)((slot + 1) >> 16);
                }
                return table->public_base + g * table->capacity + slot;
            }
        }
        if (++slot == table->capacity) slot = 0;
    }
    fprintf(stderr, "FATAL: more spawns than one run allows\n");
    exit(1);
}

static void tv_pid_entry_reset(tv_pid_table* table, uint32_t pid,
                               tv_process* proc) {
    /* At capacity 2^21 this is (g << 21) | pid. Check before multiplying:
     * a hot slot can keep spawning after its own public numbers run out.
     * Each spawn advances at most two cursors, so neither can wrap. */
    uint64_t g = atomic_fetch_add_explicit(&table->entries[pid].guard_generation,
                                            1, memory_order_relaxed);
    proc->guard_generation = g + 1;
    uint64_t limit = table->public_rows + (pid < table->public_tail);
    proc->public_pid = g < limit
                     ? table->public_base + g * table->capacity + pid
                     : borrow_pid(table, pid);
    atomic_store_explicit(&table->entries[pid].proc, proc,
                          memory_order_relaxed);
    atomic_fetch_add_explicit(&table->entries[pid].refcount, 1,
                              memory_order_relaxed);
    atomic_store_explicit(&table->entries[pid].chain_refcount, 0,
                          memory_order_relaxed);
    atomic_store_explicit(&table->entries[pid].pending_destroy_proc,
                          (tv_process*)NULL, memory_order_relaxed);
    proc->pid_gen = atomic_load_explicit(&table->entries[pid].alloc_gen,
                                         memory_order_relaxed) + 1u;
    atomic_store_explicit(&table->entries[pid].alloc_gen, proc->pid_gen,
                          memory_order_relaxed);
    atomic_store_explicit(&table->entries[pid].redirect_to, pid,
                          memory_order_release);
    atomic_store_explicit(&table->entries[pid].pin_gate, TV_PIN_OPEN,
                          memory_order_release);
}

#define TV_PID_MAG_CAP   64u
#define TV_PID_MAG_BATCH 32u
#define TV_PID_SPARE_BUSY UINT32_MAX

/* Free pids that no worker holds sit on one stack, linked through their own entries
 * (chain_refcount holds the next pid + 1 while an entry is free). A push is one compare-and-swap
 * of a ready chain. A take is one exchange of the whole stack, so no taker ever reads a link
 * another thread could change, and the stack has no A-B-A case. */
static inline uint32_t pid_free_next(tv_pid_table* table, uint32_t pid) {
    return atomic_load_explicit(&table->entries[pid].chain_refcount, memory_order_relaxed);
}

static void pid_free_push_chain(tv_pid_table* table, uint32_t first, uint32_t last, uint32_t n) {
    uint32_t head = atomic_load_explicit(&table->free_head, memory_order_relaxed);
    do {
        atomic_store_explicit(&table->entries[last].chain_refcount, head, memory_order_relaxed);
    } while (!atomic_compare_exchange_weak_explicit(&table->free_head, &head, first + 1,
                                                    memory_order_release, memory_order_relaxed));
    atomic_fetch_add_explicit(&table->free_count, n, memory_order_relaxed);
}

static uint32_t pid_free_take_all(tv_pid_table* table) {
    if (atomic_load_explicit(&table->free_head, memory_order_relaxed) == 0) return 0;
    uint32_t head = atomic_exchange_explicit(&table->free_head, 0, memory_order_acquire);
    if (head) atomic_store_explicit(&table->free_count, 0, memory_order_relaxed);
    return head;
}

static uint32_t pid_chain_adopt(tv_pid_table* table, struct tv_worker* worker, uint32_t head) {
    uint32_t pid = head - 1;
    uint32_t next = pid_free_next(table, pid);
    uint32_t n = worker->pid_mag_n;
    while (next && n < TV_PID_MAG_BATCH) {
        uint32_t q = next - 1;
        next = pid_free_next(table, q);
        worker->pid_mag[n++] = q;
    }
    worker->pid_mag_n = n;
    atomic_store_explicit(&worker->pid_spare, next, memory_order_release);
    return pid;
}

static uint32_t pid_spare_take(struct tv_worker* victim) {
    uint32_t head = atomic_load_explicit(&victim->pid_spare, memory_order_acquire);
    for (;;) {
        if (head == 0) return 0;
        if (head == TV_PID_SPARE_BUSY) {
            tv_thread_yield();
            head = atomic_load_explicit(&victim->pid_spare, memory_order_acquire);
        } else if (atomic_compare_exchange_weak_explicit(&victim->pid_spare, &head, 0,
                                                         memory_order_acquire, memory_order_acquire)) {
            return head;
        }
    }
}

__attribute__((cold, noinline))
static uint32_t pid_reclaim_spare(tv_pid_table* table, struct tv_worker* worker) {
    uint32_t head = pid_free_take_all(table);
    tv_scheduler* sched = worker->scheduler;
    if (!head && sched) {
        for (uint32_t i = 0; !head && i < sched->num_workers; i++)
            if (&sched->workers[i] != worker) head = pid_spare_take(&sched->workers[i]);
        tv_worker* mw = sched->main_worker;
        if (!head && mw && mw != worker) head = pid_spare_take(mw);
    }
    if (!head) return TV_PID_NONE;
    atomic_store_explicit(&worker->pid_spare, TV_PID_SPARE_BUSY, memory_order_release);
    return pid_chain_adopt(table, worker, head);
}

uint32_t tv_pid_table_alloc_w(tv_pid_table* table, tv_process* proc, struct tv_worker* worker) {
    uint32_t pid = TV_PID_NONE;

    if (worker) {
        if (worker->pid_mag_n) {
            pid = worker->pid_mag[--worker->pid_mag_n];
        } else {
            uint32_t head = atomic_exchange_explicit(&worker->pid_spare, TV_PID_SPARE_BUSY,
                                                     memory_order_acquire);
            if (!head) head = pid_free_take_all(table);
            if (head) pid = pid_chain_adopt(table, worker, head);
            else atomic_store_explicit(&worker->pid_spare, 0, memory_order_release);
        }
    } else {
        /* no worker to keep the rest (the root, tests): one pid, the others go back */
        uint32_t head = pid_free_take_all(table);
        if (head) {
            pid = head - 1;
            uint32_t rest = pid_free_next(table, pid);
            if (rest) {
                uint32_t last = rest - 1, n = 1;
                for (uint32_t nx; (nx = pid_free_next(table, last)) != 0; last = nx - 1) n++;
                pid_free_push_chain(table, rest - 1, last, n);
            }
        }
    }
    if (pid != TV_PID_NONE) {
        tv_pid_entry_reset(table, pid, proc);
        return pid;
    }

    pid = atomic_fetch_add_explicit(&table->next_pid, 1, memory_order_relaxed);
    if (TV_UNLIKELY(pid >= table->capacity)) {
        atomic_fetch_sub_explicit(&table->next_pid, 1, memory_order_relaxed);
        pid = worker ? pid_reclaim_spare(table, worker) : TV_PID_NONE;
        if (pid == TV_PID_NONE) return TV_PID_NONE;
    } else {
        pid = pid_fresh_slot(table, pid);
    }
    tv_pid_entry_reset(table, pid, proc);
    return pid;
}

uint32_t tv_pid_table_alloc(tv_pid_table* table, tv_process* proc) {
    return tv_pid_table_alloc_w(table, proc, NULL);
}

tv_process* tv_pid_table_get_ref(tv_pid_table* table, uint32_t pid) {
    if (pid >= table->capacity) return NULL;
    tv_pid_entry* e = &table->entries[pid];
    uint32_t gate = atomic_load_explicit(&e->pin_gate, memory_order_acquire);
    do {
        if (!(gate & TV_PIN_OPEN)) return NULL;
    } while (!atomic_compare_exchange_weak_explicit(
        &e->pin_gate, &gate, gate + TV_PIN_READER,
        memory_order_acquire, memory_order_acquire));

    tv_process* p = NULL;
    if (atomic_load_explicit(&e->redirect_to, memory_order_acquire) == pid) {
        p = atomic_load_explicit(&e->proc, memory_order_relaxed);
        if (p) tv_pid_ref_inc(table, pid);
    }
    atomic_fetch_sub_explicit(&e->pin_gate, TV_PIN_READER, memory_order_release);
    return p;
}

void tv_pid_table_on_death(tv_pid_table* table, uint32_t dead_pid,
                           uint32_t parent_pid, uint32_t parent_gen,
                           uint8_t exit_status) {
    (void)parent_pid; (void)parent_gen;
    atomic_store_explicit(&table->entries[dead_pid].last_exit_status,
                          exit_status, memory_order_relaxed);
    /* a reply token, and a descriptor wait's, minted by the dead process can no longer match the
     * entry's generation, and so cannot reach the next process given this pid */
    atomic_fetch_add_explicit(&table->entries[dead_pid].io_gen, 1, memory_order_release);
    atomic_store_explicit(&table->entries[dead_pid].redirect_to,
                          UINT32_MAX, memory_order_release);
}

static void tv_pid_free_push(tv_pid_table* table, uint32_t pid, struct tv_worker* worker) {
    if (!worker) {
        pid_free_push_chain(table, pid, pid, 1);
        return;
    }
    if (worker->pid_mag_n == TV_PID_MAG_CAP) {
        /* a full magazine gives half of itself to the table as one chain */
        uint32_t first = worker->pid_mag[--worker->pid_mag_n], last = first;
        for (uint32_t i = 1; i < TV_PID_MAG_BATCH; i++) {
            uint32_t next = worker->pid_mag[--worker->pid_mag_n];
            atomic_store_explicit(&table->entries[last].chain_refcount, next + 1, memory_order_relaxed);
            last = next;
        }
        pid_free_push_chain(table, first, last, TV_PID_MAG_BATCH);
    }
    worker->pid_mag[worker->pid_mag_n++] = pid;
}

/* A dead entry (redirect_to == UINT32_MAX) with no struct and no pin is claimed by moving its
 * redirect to TV_PID_RECYCLING: one caller wins, and to every other the entry is neither dead
 * nor alive until the winner frees it or gives it back. Under the claim the conditions are read
 * again. A destroyer or a last unpin that looked while the claim was held backed off, so a
 * winner that gives the entry back looks once more itself: its store of the redirect and their
 * stores of `proc` and `refcount` are sequentially consistent, and one side sees the other. */
#define TV_PID_RECYCLING (UINT32_MAX - 1u)
static void tv_pid_entry_recycle_w(tv_pid_table* table, uint32_t pid,
                                   uint32_t expected_gen, struct tv_worker* worker) {
    tv_pid_entry* e = &table->entries[pid];
    for (;;) {
        if (atomic_load_explicit(&e->alloc_gen, memory_order_acquire) != expected_gen) return;
        if (atomic_load_explicit(&e->redirect_to, memory_order_seq_cst) != UINT32_MAX) return;
        if (atomic_load_explicit(&e->proc, memory_order_seq_cst) != NULL) return;
        if (atomic_load_explicit(&e->refcount, memory_order_seq_cst) != 0) return;
        uint32_t dead = UINT32_MAX;
        TV_CHAOS_YIELD();
        TV_CHAOS_PROBE(TV_PROBE_RECYCLE_READ_DEAD);
        if (!atomic_compare_exchange_strong_explicit(&e->redirect_to, &dead, TV_PID_RECYCLING,
                                                     memory_order_seq_cst, memory_order_seq_cst))
            return;
        TV_CHAOS_PROBE(TV_PROBE_RECYCLE_CLAIMED);
        if (atomic_load_explicit(&e->alloc_gen, memory_order_seq_cst) == expected_gen
                && atomic_load_explicit(&e->proc, memory_order_seq_cst) == NULL
                && atomic_load_explicit(&e->refcount, memory_order_seq_cst) == 0)
            break;
        atomic_store_explicit(&e->redirect_to, UINT32_MAX, memory_order_seq_cst);
        expected_gen = atomic_load_explicit(&e->alloc_gen, memory_order_seq_cst);
    }
    tv_process* stranded = atomic_exchange_explicit(&e->pending_destroy_proc,
                                                    (tv_process*)NULL, memory_order_seq_cst);
    atomic_store_explicit(&e->chain_refcount, 0, memory_order_relaxed);
    atomic_store_explicit(&e->alloc_gen, expected_gen + 1, memory_order_release);
    atomic_store_explicit(&e->redirect_to, pid, memory_order_release);
    tv_pid_free_push(table, pid, worker);
    if (stranded)
        tv_process_finalize_struct(
            (struct tv_runtime*)stranded->core.runtime, NULL,
            stranded, NULL);
}

void tv_pid_entry_maybe_recycle_generation(tv_pid_table* table, uint32_t pid,
                                           uint32_t expected_gen) {
    tv_pid_entry_recycle_w(table, pid, expected_gen, NULL);
}

void tv_pid_entry_maybe_recycle(tv_pid_table* table, uint32_t pid) {
    if (pid >= table->capacity) return;
    uint32_t generation = atomic_load_explicit(
        &table->entries[pid].alloc_gen, memory_order_acquire);
    tv_pid_entry_maybe_recycle_generation(table, pid, generation);
}

#ifdef TV_DEBUG_COUNTERS
_Atomic uint64_t tv_dbg_pid_dec_calls = 0;
_Atomic uint64_t tv_dbg_pid_dec_zero_edge = 0;
#endif

void tv_pid_ref_dec_w(struct tv_runtime* rt, uint32_t pid,
                      struct tv_worker* worker) {
    if (!rt) return;
    tv_pid_table* table = &rt->pid_table;
    if (pid >= table->capacity) return;

#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&tv_dbg_pid_dec_calls, 1, memory_order_relaxed);
#endif
    uint32_t old = atomic_fetch_sub_explicit(
        &table->entries[pid].refcount, 1, memory_order_seq_cst);
    if (old == 0 || old >= 0x80000000u) {
        uint32_t v = atomic_load_explicit(&table->entries[pid].refcount,
                                          memory_order_relaxed);
        while (v >= 0x80000000u &&
               !atomic_compare_exchange_weak_explicit(
                   &table->entries[pid].refcount, &v, 0,
                   memory_order_acq_rel, memory_order_relaxed)) { }
        tv_pid_sat_record(1, pid, 0,
                          atomic_load(&table->entries[pid].alloc_gen),
                          TV_RET_ADDR());
        return;
    }
    if (old != 1) return;
#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&tv_dbg_pid_dec_zero_edge, 1, memory_order_relaxed);
#endif

    tv_process* pending = atomic_exchange_explicit(
        &table->entries[pid].pending_destroy_proc, (tv_process*)NULL,
        memory_order_seq_cst);
    if (pending) {
        tv_process_finalize_struct(rt, worker, pending, NULL);
    }
    tv_pid_entry_recycle_w(table, pid,
        atomic_load_explicit(&table->entries[pid].alloc_gen, memory_order_acquire), worker);
}

void tv_pid_ref_dec(struct tv_runtime* rt, uint32_t pid) {
    tv_pid_ref_dec_w(rt, pid, NULL);
}


static tv_foreign_ref_index* tv_foreign_ref_index_create(uint32_t capacity) {
    uint32_t cap = 1;
    while (cap < capacity) cap <<= 1;
    tv_foreign_ref_index* ix = TV_MALLOC(sizeof *ix);
    if (!ix) return NULL;
    ix->keys  = TV_CALLOC(cap, sizeof(void*));
    ix->slots = TV_MALLOC(cap * sizeof(uint32_t));
    if (!ix->keys || !ix->slots) {
        TV_FREE(ix->keys);
        TV_FREE(ix->slots);
        TV_FREE(ix);
        return NULL;
    }
    ix->capacity = cap;
    ix->count = 0;
    return ix;
}

int tv_foreign_ref_index_insert(tv_foreign_ref_index* ix, void* key,
                                uint32_t slot) {
    if (!key) return 0;
    if ((ix->count + 1) * 10 > ix->capacity * 7) {
        uint32_t ncap = ix->capacity * 2;
        void** nkeys = TV_CALLOC(ncap, sizeof(void*));
        uint32_t* nslots = TV_MALLOC(ncap * sizeof(uint32_t));
        if (nkeys && nslots) {
            uint32_t m = ncap - 1;
            for (uint32_t i = 0; i < ix->capacity; i++) {
                if (!ix->keys[i]) continue;
                uint32_t h = tv_foreign_ref_hash(ix->keys[i], m);
                while (nkeys[h]) h = (h + 1) & m;
                nkeys[h] = ix->keys[i];
                nslots[h] = ix->slots[i];
            }
            TV_FREE(ix->keys);
            TV_FREE(ix->slots);
            ix->keys = nkeys;
            ix->slots = nslots;
            ix->capacity = ncap;
        } else {
            TV_FREE(nkeys);
            TV_FREE(nslots);
        }
    }
    if (ix->count + 1 >= ix->capacity) return 0;
    uint32_t mask = ix->capacity - 1;
    uint32_t h = tv_foreign_ref_hash(key, mask);
    while (ix->keys[h]) {
        if (ix->keys[h] == key) return 1;
        h = (h + 1) & mask;
    }
    ix->keys[h] = key;
    ix->slots[h] = slot;
    ix->count++;
    return 1;
}

void tv_foreign_ref_index_free(tv_process* proc) {
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    proc->foreign_ref_scan_work = 0;
#endif
    tv_foreign_ref_index* ix = proc->foreign_ref_index;
    if (!ix) return;
    TV_FREE(ix->keys);
    TV_FREE(ix->slots);
    TV_FREE(ix);
    proc->foreign_ref_index = NULL;
}

void tv_foreign_ref_index_rebuild(tv_process* proc) {
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    tv_foreign_ref_index_free(proc);
#else
    tv_foreign_ref_index* ix = proc->foreign_ref_index;
    if (!ix) return;
    if (proc->num_foreign_refs <= TVFR_INDEX_THRESHOLD) {
        tv_foreign_ref_index_free(proc);
        return;
    }
    memset(ix->keys, 0, ix->capacity * sizeof(void*));
    ix->count = 0;
    for (uint32_t i = 0; i < proc->num_foreign_refs; i++) {
        if (!tv_foreign_ref_index_insert(ix, proc->foreign_refs[i].ptr, i)) {
            tv_foreign_ref_index_free(proc);
            return;
        }
    }
#endif
}

void tv_foreign_ref_index_build(tv_process* proc) {
    if (proc->foreign_ref_index || proc->num_foreign_refs <= TVFR_INDEX_THRESHOLD)
        return;
    proc->foreign_ref_index = tv_foreign_ref_index_create(proc->num_foreign_refs * 2);
    if (proc->foreign_ref_index) {
        for (uint32_t i = 0; i < proc->num_foreign_refs; i++) {
            if (!tv_foreign_ref_index_insert(proc->foreign_ref_index,
                                             proc->foreign_refs[i].ptr, i)) {
                tv_foreign_ref_index_free(proc);
                break;
            }
        }
    }
}

/* A foreign reference keeps an object of the sender's alive until this process's collector finds it
 * unseen, so it counts toward this process's next collection as external cells: about 128 bytes,
 * its record and the object it holds. A process that only receives (strings from a channel, the
 * answers of `when` expressions) and never allocates then still collects, at a safepoint
 * (typev.c, tv_safepoint_slow), and lets the senders free what it no longer holds. */
#define TV_FOREIGN_REF_CELLS 8
static void foreign_ref_charge(tv_process* proc, int64_t n) {
    tv_gc* gc = proc->core.gc;
    if (!gc || !n) return;
    int64_t c = n * TV_FOREIGN_REF_CELLS;
    gc->ext_cells += c;
    if (gc->ext_cells < 0) gc->ext_cells = 0;
    if (c > 0) gc->alloc_trip -= c;
}

void tv_foreign_ref_add(tv_process* proc, void* ptr,
                         uint32_t owner_pid,
                         uint32_t export_handle) {
    uint32_t export_gen = 0;
    tv_export_control* export_control = NULL;
    {
        tv_runtime* rt = (tv_runtime*)proc->core.runtime;
        if (rt && owner_pid < rt->pid_table.capacity) {
            uint32_t owner_gen = atomic_load_explicit(
                &rt->pid_table.entries[owner_pid].alloc_gen,
                memory_order_acquire);
            tv_export_table* et = tv_export_table_for_owner(
                &rt->pid_table, owner_pid, owner_gen);
            if (et)
                export_control = tv_export_capture_lease(et, export_handle,
                                                         &export_gen);
        }
    }
    tv_foreign_ref_add_lease(proc, ptr, owner_pid, export_handle,
                             export_gen, export_control);
}

void tv_foreign_ref_add_lease(tv_process* proc, void* ptr,
                              uint32_t owner_pid,
                              uint32_t export_handle,
                              uint32_t export_gen,
                              tv_export_control* export_control) {
    if (proc->num_foreign_refs >= proc->cap_foreign_refs) {
        proc->cap_foreign_refs = proc->cap_foreign_refs
                                  ? proc->cap_foreign_refs * 2 : 8;
        proc->foreign_refs = TV_REALLOC(proc->foreign_refs,
            proc->cap_foreign_refs * sizeof(tv_foreign_ref));
    }

    uint32_t owner_gen = 0;
    {
        tv_runtime* rt = (tv_runtime*)proc->core.runtime;
        if (rt && owner_pid < rt->pid_table.capacity) {
            owner_gen = atomic_load_explicit(
                &rt->pid_table.entries[owner_pid].alloc_gen,
                memory_order_acquire);
            tv_pid_ref_inc(&rt->pid_table, owner_pid);
        }
    }

    proc->features |= TV_FEAT_HAS_FOREIGN_REFS;
    foreign_ref_charge(proc, 1);
    uint32_t idx = proc->num_foreign_refs++;
    proc->foreign_refs[idx] = (tv_foreign_ref){
        .ptr = ptr,
        .owner_pid = owner_pid,
        .export_handle = export_handle,
        .owner_gen = owner_gen,
        .export_gen = export_gen,
        .export_control = export_control,
        .seen = 0
    };

    if (proc->foreign_ref_index) {
        if (!tv_foreign_ref_index_insert(proc->foreign_ref_index, ptr, idx))
            tv_foreign_ref_index_free(proc);
    }
#ifndef TV_FOREIGN_REF_LAZY_INDEX
    else if (proc->num_foreign_refs > TVFR_INDEX_THRESHOLD) {
        tv_foreign_ref_index_build(proc);
    }
#endif
}

#define TV_EXPORT_RELEASE_BATCH 64
typedef struct tv_export_release_batch {
    tv_export_control* control;
    tv_export_release_item items[TV_EXPORT_RELEASE_BATCH];
    uint32_t count;
    uint32_t control_releases;
} tv_export_release_batch;

static void foreign_release_batch_flush(tv_export_release_batch* b) {
    if (!b->control || b->count == 0) return;
    tv_export_release_batch_control(b->control, b->items, b->count);
    tv_export_control_release_many(b->control, b->control_releases);
    b->control = NULL;
    b->count = 0;
    b->control_releases = 0;
}

static void foreign_release_batch_add(tv_export_release_batch* b,
                                      tv_export_control* control,
                                      uint32_t handle,
                                      uint32_t generation) {
    if (!control) return;
    if (b->control != control || b->count == TV_EXPORT_RELEASE_BATCH) {
        foreign_release_batch_flush(b);
        b->control = control;
    }
    b->items[b->count++] = (tv_export_release_item){
        .handle = handle,
        .generation = generation
    };
    b->control_releases++;
}

void tv_foreign_ref_interior_reset(tv_process* proc) {
    proc->fr_interior_n = 0;
    proc->fr_retain_all = 0;
}

void tv_foreign_ref_interior_note(tv_process* proc, void* ptr) {
    if (proc->fr_retain_all) return;
    if (!tvgc_in_cage(ptr)) { proc->fr_retain_all = 1; return; }
    void* arena = tvgc_arena_of(ptr);
    for (uint8_t i = 0; i < proc->fr_interior_n; i++)
        if (proc->fr_interior[i] == arena) return;
    if (proc->fr_interior_n == TV_FR_INTERIOR_MAX) { proc->fr_retain_all = 1; return; }
    proc->fr_interior[proc->fr_interior_n++] = arena;
}

static inline void* arena_owner(void* arena) {
    return atomic_load_explicit(&((tvgc_arena*)arena)->owner, memory_order_relaxed);
}

void tv_foreign_ref_retain_interior(tv_process* proc) {
    if (!proc->fr_interior_n && !proc->fr_retain_all) return;
    for (uint32_t i = 0; i < proc->num_foreign_refs; i++) {
        tv_foreign_ref* r = &proc->foreign_refs[i];
        if (r->seen) continue;
        if (proc->fr_retain_all || !tvgc_in_cage(r->ptr)) { r->seen = 1; continue; }
        void* ra = tvgc_arena_of(r->ptr);
        void* ro = arena_owner(ra);
        for (uint8_t k = 0; k < proc->fr_interior_n; k++) {
            void* ia = proc->fr_interior[k];
            if (ia == ra) { r->seen = 1; break; }
            void* io = arena_owner(ia);
            if (!ro || !io || ro == io) { r->seen = 1; break; }
        }
    }
}

void tv_foreign_ref_sweep(tv_process* proc, tv_runtime* rt) {
    if (!proc || proc->num_foreign_refs == 0) return;
    tv_foreign_ref_retain_interior(proc);

    tv_export_release_batch batch = {0};
    uint32_t alive = 0;
    for (uint32_t i = 0; i < proc->num_foreign_refs; i++) {
        if (proc->foreign_refs[i].seen) {
            foreign_release_batch_flush(&batch);
            proc->foreign_refs[alive++] = proc->foreign_refs[i];
        } else {
#if defined(__SANITIZE_ADDRESS__) || TV_HAS_FEATURE(address_sanitizer)
            {
                extern int tv_export_log_on(void);
                if (tv_export_log_on())
                    fprintf(stderr, "[exlog frdrop] proc=%u ptr=%p h=%u owner=%u\n",
                            proc->pid, proc->foreign_refs[i].ptr,
                            proc->foreign_refs[i].export_handle,
                            proc->foreign_refs[i].owner_pid);
            }
#endif
            if (proc->foreign_refs[i].export_handle != 0) {
                tv_export_table* et = tv_export_table_for_owner(
                    &rt->pid_table, proc->foreign_refs[i].owner_pid,
                    proc->foreign_refs[i].owner_gen);
                if (proc->foreign_refs[i].export_control)
                    foreign_release_batch_add(&batch,
                                              proc->foreign_refs[i].export_control,
                                              proc->foreign_refs[i].export_handle,
                                              proc->foreign_refs[i].export_gen);
                else if (et)
                    tv_export_release(et, proc->foreign_refs[i].export_handle,
                                      proc->foreign_refs[i].export_gen);
#ifdef TVGC_VERIFY
                else atomic_fetch_add_explicit(&tv_p10_skipped_clears, 1,
                                               memory_order_relaxed);
#endif
            }
            tv_pid_ref_dec(rt, proc->foreign_refs[i].owner_pid);
        }
    }
    foreign_release_batch_flush(&batch);
    foreign_ref_charge(proc, -(int64_t)(proc->num_foreign_refs - alive));
    proc->num_foreign_refs = alive;
    tv_foreign_ref_index_rebuild(proc);
}

void tv_foreign_ref_cleanup_on_death(tv_process* proc,
                                      tv_process* parent,
                                      tv_runtime* rt,
                                      tv_pending_adopt_data* pdata) {
    if (proc->num_foreign_refs == 0) return;

    tv_foreign_ref* mig = NULL;
    if (parent && pdata)
        mig = TV_MALLOC(proc->num_foreign_refs * sizeof(tv_foreign_ref));

    tv_export_release_batch batch = {0};
    for (uint32_t i = 0; i < proc->num_foreign_refs; i++) {
#if defined(__SANITIZE_ADDRESS__) || TV_HAS_FEATURE(address_sanitizer)
        {
            extern int tv_export_log_on(void);
            if (tv_export_log_on())
                fprintf(stderr, "[exlog frdeath] proc=%u ptr=%p h=%u owner=%u seen=%d xfer=%d\n",
                        proc->pid, proc->foreign_refs[i].ptr,
                        proc->foreign_refs[i].export_handle,
                        proc->foreign_refs[i].owner_pid,
                        (int)proc->foreign_refs[i].seen,
                        (int)(proc->foreign_refs[i].seen && parent != NULL));
        }
#endif
        if (proc->foreign_refs[i].seen && mig) {
            foreign_release_batch_flush(&batch);
            mig[pdata->migrated_refs_count] = proc->foreign_refs[i];
            pdata->migrated_refs_count++;
        } else {
            if (proc->foreign_refs[i].export_handle != 0) {
                tv_export_table* et = tv_export_table_for_owner(
                    &rt->pid_table, proc->foreign_refs[i].owner_pid,
                    proc->foreign_refs[i].owner_gen);
                if (proc->foreign_refs[i].export_control)
                    foreign_release_batch_add(&batch,
                                              proc->foreign_refs[i].export_control,
                                              proc->foreign_refs[i].export_handle,
                                              proc->foreign_refs[i].export_gen);
                else if (et)
                    tv_export_release(et, proc->foreign_refs[i].export_handle,
                                      proc->foreign_refs[i].export_gen);
#ifdef TVGC_VERIFY
                else atomic_fetch_add_explicit(&tv_p10_skipped_clears, 1,
                                               memory_order_relaxed);
#endif
            }
            tv_pid_ref_dec(rt, proc->foreign_refs[i].owner_pid);
        }
    }
    foreign_release_batch_flush(&batch);

    if (mig) {
        if (pdata->migrated_refs_count > 0) {
            pdata->migrated_refs = mig;
        } else {
            TV_FREE(mig);
        }
    }

    proc->num_foreign_refs = 0;
    tv_foreign_ref_index_free(proc);
}

void tv_foreign_ref_adopt(tv_process* proc, const tv_foreign_ref* refs,
                           uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (proc->num_foreign_refs >= proc->cap_foreign_refs) {
            proc->cap_foreign_refs = proc->cap_foreign_refs
                                      ? proc->cap_foreign_refs * 2 : 8;
            proc->foreign_refs = TV_REALLOC(proc->foreign_refs,
                proc->cap_foreign_refs * sizeof(tv_foreign_ref));
        }
        proc->features |= TV_FEAT_HAS_FOREIGN_REFS;
        foreign_ref_charge(proc, 1);
        uint32_t idx = proc->num_foreign_refs++;
        proc->foreign_refs[idx] = refs[i];

        if (proc->foreign_ref_index) {
            if (!tv_foreign_ref_index_insert(proc->foreign_ref_index,
                                             refs[i].ptr, idx))
                tv_foreign_ref_index_free(proc);
        }
#ifndef TV_FOREIGN_REF_LAZY_INDEX
        else if (proc->num_foreign_refs > TVFR_INDEX_THRESHOLD) {
            tv_foreign_ref_index_build(proc);
        }
#endif
    }
}


tv_pending_adopt_data* tv_pg_detach_for_adoption(tv_gc* gc) {
    tv_pending_adopt_data* pdata = TV_MALLOC(sizeof(*pdata));
    if (!pdata) {
        fprintf(stderr, "FATAL: tv_pg_detach_for_adoption: malloc failed\n");
        abort();
    }
    memset(pdata, 0, sizeof(*pdata));

    tvgc_detach(gc, &pdata->pkg);

    pdata->adopted_export_tables = NULL;
    pdata->adopted_export_tables_count = 0;
    pdata->migrated_refs = NULL;
    pdata->migrated_refs_count = 0;
    pdata->result_ptr = NULL;
    pdata->next = NULL;

    return pdata;
}

void tv_pg_signal_adoption(tv_process* child, tv_process* parent,
                            tv_pending_adopt_data* pdata) {
    if (child->result_is_ptr)
        pdata->result_ptr = (void*)child->result.ptr;
    else
        pdata->result_ptr = NULL;
    pdata->wrapper = child->wrapper;

    tv_pending_adopt_data* old_head = atomic_load_explicit(
        &parent->core.adoption_queue, memory_order_relaxed);
    do {
        pdata->next = old_head;
    } while (!atomic_compare_exchange_weak_explicit(
        &parent->core.adoption_queue, &old_head, pdata,
        memory_order_release, memory_order_relaxed));
}

static void pg_classify_roots(tv_gc* gc, void* ctx) {
    tv_process* proc = (tv_process*)ctx;

    if (proc->result_is_ptr && proc->result.ptr)
        tvgc_mark_object(gc, (void*)proc->result.ptr);

    tv_export_mark_roots(&proc->export_table,
                         (void (*)(void*, void*))tvgc_mark_object, gc);
    for (uint32_t i = 0; i < proc->num_adopted_exports; i++)
        tv_export_mark_roots(proc->adopted_exports[i],
                             (void (*)(void*, void*))tvgc_mark_object, gc);
}

void tv_pg_mark_for_foreign_ref_classification(tv_process* proc) {
    if (proc->num_foreign_refs == 0) return;

    for (uint32_t i = 0; i < proc->num_foreign_refs; i++)
        proc->foreign_refs[i].seen = 0;
    tv_foreign_ref_interior_reset(proc);

    tvgc_mark_only(proc->core.gc, pg_classify_roots, proc);
    tv_foreign_ref_retain_interior(proc);
}

typedef struct export_root_buffer {
    void** items;
    size_t count, capacity;
} export_root_buffer;

static void append_export_root(void* ctx, void* ptr) {
    export_root_buffer* roots = ctx;
    if (roots->count == roots->capacity) {
        roots->capacity *= 2;
        roots->items = TV_REALLOC(roots->items, roots->capacity * sizeof(void*));
    }
    roots->items[roots->count++] = ptr;
}

#ifdef TV_PG_TRACE
typedef struct pg_census {
    uint32_t arenas;
    uint32_t huge;
    uint64_t used_cells;
    uint64_t blocks;
} pg_census;

static int pg_trace_active;

static void read_pg_trace(void) {
    pg_trace_active = tv_env_has("TV_PG_TRACE");
}

int tv_pg_trace_enabled(void) {
    static tv_once_t once = TV_ONCE_INIT;
    tv_once(&once, read_pg_trace);
    return pg_trace_active;
}

static pg_census pg_take_census(tv_gc* gc) {
    pg_census c = { gc->arena_count, gc->huge.count, 0, 0 };
    for (uint32_t i = 0; i < gc->arena_count; i++) {
        tvgc_arena* a = gc->arenas[i];
        c.used_cells += a->bump_cell - TVGC_FIRST_CELL;
        const tvgc_bmword* blk = tvgc_arena_block_bm(a);
        size_t end = (a->bump_cell + TVGC_BM_WORD_BITS - 1) / TVGC_BM_WORD_BITS;
        for (size_t w = TVGC_FIRST_BM_WORD; w < end; w++)
            c.blocks += (uint64_t)__builtin_popcountll((unsigned long long)blk[w]);
    }
    return c;
}

static void pg_trace(tv_process* proc, const char* path, const pg_census* before,
                     uint64_t donor_ns) {
    if (!tv_pg_trace_enabled()) return;
    pg_census now = pg_take_census(proc->core.gc);
    fprintf(stderr, "[pg] pid=%u path=%s result_ptr=%u arenas=%u->%u used_cells=%llu->%llu "
                    "blocks=%llu->%llu huge=%u->%u donor_ns=%llu\n",
            proc->pid, path, (unsigned)proc->result_is_ptr, before->arenas, now.arenas,
            (unsigned long long)before->used_cells, (unsigned long long)now.used_cells,
            (unsigned long long)before->blocks, (unsigned long long)now.blocks,
            before->huge, now.huge, (unsigned long long)donor_ns);
}
#else
#define pg_trace(proc, path, before, donor_ns) ((void)0)
#endif

tv_pending_adopt_data* tv_pg_full(tv_process* proc, tv_process* parent) {
#ifdef TV_PG_TRACE
    pg_census c0 = {0, 0, 0, 0};
    if (tv_pg_trace_enabled()) c0 = pg_take_census(proc->core.gc);
#endif
    if (!parent) {
        tv_runtime* rt = (tv_runtime*)proc->core.runtime;
        tv_foreign_ref_cleanup_on_death(proc, NULL, rt, NULL);
        if ((atomic_load_explicit(&proc->child_refcount,
                                  memory_order_acquire) & ~TV_CHILD_DEAD) == 0) {
            if (tv_process_exports_all_empty(proc)
                && !(proc->features & TV_FEAT_PUBLISHED_GLOBAL)) {
#ifdef TVGC_VERIFY
                tv_verify_exports_empty(proc, "tv_pg_full parentless");
#endif
                pg_trace(proc, "orphan-destroy", &c0, 0);
                tv_gc_destroy_all_arenas(proc->core.gc);
            } else {
                pg_trace(proc, "orphan-park", &c0, 0);
                tv_pending_adopt_data* pd =
                    tv_pg_detach_for_adoption(proc->core.gc);
                hc_detach_export_tables(proc, pd);
                tv_runtime_park_orphan(rt, pd);
            }
        } else pg_trace(proc, "attached", &c0, 0);
        return NULL;
    }

    tv_gc* gc = proc->core.gc;
    tv_runtime* rt = (tv_runtime*)proc->core.runtime;
#ifdef TV_PG_TRACE
    uint64_t t0 = tv_pg_trace_enabled() ? tv_now_ns() : 0;
#endif

    tv_pg_mark_for_foreign_ref_classification(proc);

    export_root_buffer roots = {TV_MALLOC(16 * sizeof(void*)), 0, 16};
    if (proc->result_is_ptr && proc->result.ptr)
        append_export_root(&roots, (void*)proc->result.ptr);
    tv_export_mark_roots(&proc->export_table, append_export_root, &roots);
    for (uint32_t ai = 0; ai < proc->num_adopted_exports; ai++)
        tv_export_mark_roots(proc->adopted_exports[ai], append_export_root, &roots);

    tv_gc_retain_only(gc, roots.items, roots.count);
    TV_FREE(roots.items);
    pg_trace(proc, "prune-graft", &c0, t0 ? tv_now_ns() - t0 : 0);

    tv_pending_adopt_data* pdata = tv_pg_detach_for_adoption(gc);

    hc_detach_export_tables(proc, pdata);

    tv_foreign_ref_cleanup_on_death(proc, parent, rt, pdata);

    return pdata;
}

void tv_pg_merge_adopt_packages(tv_pending_adopt_data* dest,
                                 tv_pending_adopt_data* src,
                                 tv_runtime* rt) {
    if (!tvgc_package_merge(&dest->pkg, &src->pkg)) {
        src->next = NULL;
        tv_pg_reclaim_chain(rt, src);
        return;
    }

    if (src->adopted_export_tables_count > 0) {
        uint32_t need = dest->adopted_export_tables_count +
                        src->adopted_export_tables_count;
        tv_export_table** grown = TV_REALLOC(
            dest->adopted_export_tables, need * sizeof(tv_export_table*));
        if (grown) {
            dest->adopted_export_tables = grown;
            memcpy(&dest->adopted_export_tables[dest->adopted_export_tables_count],
                   src->adopted_export_tables,
                   src->adopted_export_tables_count * sizeof(tv_export_table*));
            dest->adopted_export_tables_count = need;
        } else {
            for (uint32_t i = 0; i < src->adopted_export_tables_count; i++) {
                tv_export_table_destroy(src->adopted_export_tables[i]);
                TV_FREE(src->adopted_export_tables[i]);
            }
        }
        TV_FREE(src->adopted_export_tables);
    }

    if (src->migrated_refs_count > 0) {
        uint32_t need = dest->migrated_refs_count + src->migrated_refs_count;
        tv_foreign_ref* grown = TV_REALLOC(
            dest->migrated_refs, need * sizeof(tv_foreign_ref));
        if (grown) {
            dest->migrated_refs = grown;
            memcpy(&dest->migrated_refs[dest->migrated_refs_count],
                   src->migrated_refs,
                   src->migrated_refs_count * sizeof(tv_foreign_ref));
            dest->migrated_refs_count = need;
        } else if (rt) {
            for (uint32_t i = 0; i < src->migrated_refs_count; i++)
                tv_pid_ref_dec(rt, src->migrated_refs[i].owner_pid);
        }
        TV_FREE(src->migrated_refs);
    }

    if (src->chan_refs) {
        tv_proc_chan_ref* tail = src->chan_refs;
        while (tail->next) tail = tail->next;
        tail->next = dest->chan_refs;
        dest->chan_refs = src->chan_refs;
    }

    TV_FREE(src);
}

void tv_pg_destroy_adopt_package(tv_pending_adopt_data* pdata,
                                  tv_runtime* rt) {
    tvgc_package_discard(&pdata->pkg, tvgc_vm_finalize, NULL);

    for (uint32_t i = 0; i < pdata->adopted_export_tables_count; i++) {
        tv_export_table_destroy(pdata->adopted_export_tables[i]);
        TV_FREE(pdata->adopted_export_tables[i]);
    }
    TV_FREE(pdata->adopted_export_tables);

    for (uint32_t i = 0; rt && i < pdata->migrated_refs_count; i++) {
        tv_foreign_ref* fr = &pdata->migrated_refs[i];
        if (fr->export_handle != 0) {
            tv_export_table* et = tv_export_table_for_owner(
                &rt->pid_table, fr->owner_pid, fr->owner_gen);
            if (fr->export_control)
                tv_export_release_control(fr->export_control,
                                          fr->export_handle, fr->export_gen);
            else if (et) tv_export_release(et, fr->export_handle, fr->export_gen);
        }
        tv_export_control_release(fr->export_control);
        tv_pid_ref_dec(rt, fr->owner_pid);
    }
    TV_FREE(pdata->migrated_refs);
    tv_chan_refs_release(pdata->chan_refs, rt);

    TV_FREE(pdata);
}

void tv_await_leave(tv_process* proc) {
    tv_proc_wrapper* w = atomic_load_explicit(&proc->await_on, memory_order_acquire);
    if (!w) return;
    while (atomic_exchange_explicit(&w->await_lock, 1, memory_order_acquire)) {
        tv_cpu_pause();
    }
    if (atomic_load_explicit(&proc->await_on, memory_order_relaxed) == w) {
        tv_process** link = &w->awaiters;
        while (*link && *link != proc) link = &(*link)->await_next;
        if (*link) *link = proc->await_next;
        proc->await_next = NULL;
        atomic_store_explicit(&proc->await_on, NULL, memory_order_relaxed);
    }
    atomic_store_explicit(&w->await_lock, 0, memory_order_release);
}

tv_deliver_result_info tv_deliver_result(tv_process* proc, tv_process* parent) {
    TV_DBG_HOT("[DBG][proc] deliver_result ENTER pid=%u parent_pid=%u\n",
            proc->pid, parent ? parent->pid : 0);

    tv_process* waiter = NULL;

    tv_proc_wrapper* wrapper = proc->wrapper;
    if (wrapper) {

        atomic_store_explicit((_Atomic uint8_t*)&wrapper->result_is_ptr,
                              proc->result_is_ptr, memory_order_relaxed);
        atomic_store_explicit((_Atomic uint8_t*)&wrapper->result_is_null,
                              proc->result_is_null, memory_order_relaxed);
        atomic_store_explicit((_Atomic uint64_t*)&wrapper->result.u64,
                              proc->result.u64, memory_order_release);
        wrapper->exit_status   = wrapper->exit_crashed;
        wrapper->error_code    = proc->error_code;
        wrapper->error_msg     = proc->error_msg;
        wrapper->error_msg_len = proc->error_msg_len;
        if (proc->error_msg) {
            TV_STAT_INC((tv_runtime*)proc->core.runtime, error_msgs_transferred);
        }
        proc->error_msg = NULL;

        while (atomic_exchange_explicit(&wrapper->await_lock, 1,
                                         memory_order_acquire)) {
            tv_cpu_pause();
        }

        atomic_store_explicit(&wrapper->state, TV_PROC_WRAPPER_COMPLETED,
                              memory_order_release);

        tv_process* queued = wrapper->awaiters;
        wrapper->awaiters = NULL;
        uint32_t w_pid = wrapper->pid;

        if (atomic_exchange_explicit(&wrapper->pid_ref_held, 0,
                                      memory_order_acq_rel)) {
            tv_pid_ref_dec((tv_runtime*)proc->core.runtime, w_pid);
        }

        while (queued) {
            tv_process* next = queued->await_next;
            queued->await_next = NULL;
            atomic_store_explicit(&queued->await_on, NULL, memory_order_release);
            if (tv_ps_join_wake(&queued->packed_state, (uintptr_t)w_pid + 1)) {
                queued->await_next = waiter;
                waiter = queued;
            } else {
                TV_DBG_HOT("[DBG][proc] deliver_result pid=%u lost wake claim awaiter_pid=%u\n",
                        proc->pid, queued->pid);
            }
            queued = next;
        }
        if (waiter) {
            atomic_store_explicit(&wrapper->header._gc_immortal, 0,
                                  memory_order_relaxed);
        }

        atomic_store_explicit(&wrapper->await_lock, 0, memory_order_release);

        uint8_t dw_xs = wrapper->exit_crashed;
        for (tv_process* wp = waiter; wp; wp = wp->await_next) {
            TV_DBG_HOT("[DBG][proc] deliver_result pid=%u waking awaiter_pid=%u exit=%u\n",
                    proc->pid, wp->pid, dw_xs);
            TV_TRACE_DW(wrapper, proc->pid, wp->pid,
                        wp->await_reg, (uint32_t)dw_xs);
            wp->core.base[wp->await_reg].u64 = (uint64_t)dw_xs;
        }

    }

    tv_ps_mark_dead(&proc->packed_state);

    uint8_t flags = (waiter != NULL);
    TV_DBG_HOT("[DBG][proc] deliver_result pid=%u awaiter=%d\n",
            proc->pid, waiter != NULL);
    return (tv_deliver_result_info){ .waiter = waiter, .flags = flags };
}

static void tv_adopt_export_tables(tv_process* parent,
                                    tv_pending_adopt_data* pdata) {
    tv_proc_chan_take(parent, pdata->chan_refs);
    pdata->chan_refs = NULL;
    if (pdata->adopted_export_tables_count == 0) return;

    uint32_t need = parent->num_adopted_exports +
                    pdata->adopted_export_tables_count;
    if (need > parent->cap_adopted_exports) {
        uint32_t new_cap = need * 2;
        if (new_cap < 4) new_cap = 4;
        parent->adopted_exports = TV_REALLOC(parent->adopted_exports,
                                           new_cap * sizeof(tv_export_table*));
        parent->cap_adopted_exports = new_cap;
    }
    memcpy(&parent->adopted_exports[parent->num_adopted_exports],
           pdata->adopted_export_tables,
           pdata->adopted_export_tables_count * sizeof(tv_export_table*));
    parent->num_adopted_exports = need;
    parent->features |= TV_FEAT_HAS_ADOPTED_ETS;

    TV_FREE(pdata->adopted_export_tables);
    pdata->adopted_export_tables = NULL;
    pdata->adopted_export_tables_count = 0;
}


static void hc_drain_adoption_queue(tv_process* proc, tv_process* parent,
                                     tv_runtime* rt) {
    tv_pending_adopt_data* adq = atomic_exchange_explicit(
        &proc->core.adoption_queue, NULL, memory_order_acquire);
    while (adq) {
        tv_pending_adopt_data* next = adq->next;
        if (parent) {
            void* result = adq->result_ptr;
            void* wrapper = adq->wrapper;
            tv_adopt_export_tables(proc, adq);
            if (adq->migrated_refs_count > 0) {
                tv_foreign_ref_adopt(proc, adq->migrated_refs,
                                     adq->migrated_refs_count);
                TV_FREE(adq->migrated_refs);
                adq->migrated_refs = NULL;
                adq->migrated_refs_count = 0;
            }
            tv_gc_adopt_from_package(proc->core.gc, adq);
            if (result && proc->core.gc->state == TVGC_STATE_MARK)
                tvgc_mark_object(proc->core.gc, result);
            if (result && wrapper)
                tv_gc_write_barrier_ptr_fn(proc->core.gc, wrapper, result);
        } else {
            adq->next = NULL;
            tv_pg_reclaim_chain(rt, adq);
        }
        adq = next;
    }
}

static void hc_drain_and_merge_adoption_queue(tv_process* proc,
                                               tv_process* parent,
                                               tv_runtime* rt,
                                               tv_pending_adopt_data* pdata) {
    tv_pending_adopt_data* chain = atomic_exchange_explicit(
        &proc->core.adoption_queue, NULL, memory_order_acquire);
    while (chain) {
        tv_pending_adopt_data* next = chain->next;
        if (parent && pdata) {
            tv_pg_merge_adopt_packages(pdata, chain, rt);
        } else {
            chain->next = NULL;
            tv_pg_reclaim_chain(rt, chain);
        }
        chain = next;
    }
}

/* The no-package rows still hold a queue. A live parent receives it as one
   merged package; only a true orphan may destroy it. */
static void hc_forward_adoption_queue(tv_process* proc, tv_process* parent,
                                       tv_runtime* rt) {
    tv_pending_adopt_data* chain = atomic_exchange_explicit(
        &proc->core.adoption_queue, NULL, memory_order_acquire);
    if (!chain) return;
    if (!parent) {
        tv_pg_reclaim_chain(rt, chain);
        return;
    }
    tv_pending_adopt_data* pdata = chain;
    chain = chain->next;
    while (chain) {
        tv_pending_adopt_data* next = chain->next;
        tv_pg_merge_adopt_packages(pdata, chain, rt);
        chain = next;
    }
    tv_pg_signal_adoption(proc, parent, pdata);
}

static void hc_detach_export_tables(tv_process* proc,
                                     tv_pending_adopt_data* pdata) {
    tv_proc_chan_detach(proc, &pdata->chan_refs);
    uint32_t n_tables = 0;
    int has_own = !tv_export_table_is_empty(&proc->export_table);
    if (has_own) n_tables++;
    n_tables += proc->num_adopted_exports;
    if (n_tables == 0) return;

    tv_export_table** tables = TV_MALLOC(n_tables * sizeof(tv_export_table*));
    uint32_t ti = 0;
    if (has_own) {
        tv_export_table* et = TV_MALLOC(sizeof(tv_export_table));
        tv_export_table_move_from(et, &proc->export_table);
        tables[ti++] = et;
    }
    for (uint32_t ei = 0; ei < proc->num_adopted_exports; ei++)
        tables[ti++] = proc->adopted_exports[ei];
    TV_FREE(proc->adopted_exports);
    proc->adopted_exports = NULL;
    proc->num_adopted_exports = 0;
    proc->cap_adopted_exports = 0;
    pdata->adopted_export_tables = tables;
    pdata->adopted_export_tables_count = n_tables;
}

void tv_proc_detach_error_message(tv_process* proc) {
    if (!proc->error_msg) return;
    if (proc->error_msg_len > 0) return;
    tv_string* str = (tv_string*)proc->error_msg;
    uint32_t len = (uint32_t)str->len;
    void* copy = TV_MALLOC(len ? len : 1);
    if (copy && len) memcpy(copy, str->data, len);
    proc->error_msg = copy;
    proc->error_msg_len = copy ? len : 0;
}

static void hc_execute_pg(tv_process* proc, tv_process* parent,
                           tv_runtime* rt) {
    if (proc->core.gc->arena_count == 0
        && proc->core.gc->huge.count == 0
        && proc->num_foreign_refs == 0
        && !(proc->features & TV_FEAT_HAS_ADOPTED_ETS)
        && tv_export_table_is_empty(&proc->export_table)) {
        hc_forward_adoption_queue(proc, parent, rt);
        return;
    }

    hc_drain_adoption_queue(proc, parent, rt);
#ifdef TV_PG_TRACE
    pg_census c0 = {0, 0, 0, 0};
    if (tv_pg_trace_enabled()) c0 = pg_take_census(proc->core.gc);
#endif

    if (!(proc->features & (TV_FEAT_PG_FP1 | TV_FEAT_PUBLISHED_GLOBAL))
        && tv_process_exports_all_empty(proc)
        && (atomic_load_explicit(&proc->child_refcount, memory_order_acquire)
            & ~TV_CHILD_DEAD) == 0) {
        tv_foreign_ref_cleanup_on_death(proc, NULL, rt, NULL);
#ifdef TVGC_VERIFY
        tv_verify_exports_empty(proc, "hc FP1");
#endif
        pg_trace(proc, "destroy", &c0, 0);
        tv_gc_destroy_all_arenas(proc->core.gc);
        hc_forward_adoption_queue(proc, parent, rt);
        return;
    }

    if (proc->num_foreign_refs == 0 && parent) {
        pg_trace(proc, "graft", &c0, 0);
        tv_pending_adopt_data* pdata =
            tv_pg_detach_for_adoption(proc->core.gc);
        hc_detach_export_tables(proc, pdata);
        hc_drain_and_merge_adoption_queue(proc, parent, rt, pdata);
        tv_pg_signal_adoption(proc, parent, pdata);
        return;
    }

    if (proc->core.gc->arena_count <= TV_PG_SKIP_PRUNE_THRESHOLD) {
        if (parent) {
#ifdef TV_PG_TRACE
            uint64_t t0 = tv_pg_trace_enabled() ? tv_now_ns() : 0;
#endif
            tv_pg_mark_for_foreign_ref_classification(proc);
            pg_trace(proc, "classify-graft", &c0, t0 ? tv_now_ns() - t0 : 0);
            tv_pending_adopt_data* pdata =
                tv_pg_detach_for_adoption(proc->core.gc);
            hc_detach_export_tables(proc, pdata);
            tv_foreign_ref_cleanup_on_death(proc, parent, rt, pdata);
            hc_drain_and_merge_adoption_queue(proc, parent, rt, pdata);
            tv_pg_signal_adoption(proc, parent, pdata);
        } else {
            tv_foreign_ref_cleanup_on_death(proc, NULL, rt, NULL);
            if ((atomic_load_explicit(&proc->child_refcount,
                                      memory_order_acquire) & ~TV_CHILD_DEAD) == 0) {
                if (tv_process_exports_all_empty(proc)
                    && !(proc->features & TV_FEAT_PUBLISHED_GLOBAL)) {
#ifdef TVGC_VERIFY
                    tv_verify_exports_empty(proc, "hc FP3 orphan");
#endif
                    pg_trace(proc, "orphan-destroy", &c0, 0);
                    tv_gc_destroy_all_arenas(proc->core.gc);
                } else {
                    pg_trace(proc, "orphan-park", &c0, 0);
                    tv_pending_adopt_data* pd =
                        tv_pg_detach_for_adoption(proc->core.gc);
                    hc_detach_export_tables(proc, pd);
                    tv_runtime_park_orphan(rt, pd);
                }
            } else pg_trace(proc, "attached", &c0, 0);
            hc_drain_and_merge_adoption_queue(proc, NULL, rt, NULL);
        }
        return;
    }

    {
        tv_pending_adopt_data* pdata = tv_pg_full(proc, parent);
        hc_drain_and_merge_adoption_queue(proc, parent, rt, pdata);
        if (parent && pdata) {
            tv_pg_signal_adoption(proc, parent, pdata);
        }
    }
}

static void hc_route_waiter(tv_deliver_result_info* dr,
                             struct tv_worker* cached_worker) {
    tv_process* wp = dr->waiter;
    while (wp) {
        tv_process* next = wp->await_next;
        wp->await_next = NULL;
        tv_worker* target = (tv_worker*)wp->core.current_worker;
        if (target && target == cached_worker) {
            tv_scheduler_push_local(cached_worker, wp);
        } else if (target) {
            tv_scheduler_submit_to_worker(target, wp);
        } else {
            tv_scheduler_submit(wp->core.scheduler, wp);
        }
        wp = next;
    }
}

void tv_proc_settle_exit(tv_process* proc, int crashed) {
    uint8_t code = TV_ERR_NONE;
    if (crashed) {
        code = proc->error_code;
        if (code == TV_ERR_LINK_CASCADE ||
            (code == TV_ERR_NONE &&
             (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)))
            code = atomic_load_explicit(&proc->exit_status, memory_order_relaxed);
        else if (code == TV_ERR_NONE)
            code = TV_ERR_GENERIC;
    }
    proc->error_code = code;
    if (proc->wrapper) {
        proc->wrapper->exit_crashed  = (uint8_t)(crashed != 0);
        proc->wrapper->exit_code_raw = code;
    }
    atomic_store_explicit(&proc->exit_status, crashed ? 1 : 0, memory_order_relaxed);
}

static void tv_proc_forward_left(tv_process* proc);

void handle_completion(tv_process* proc, int run_status) {
    TV_DBG_HOT("[DBG][proc] completion ENTER pid=%u status=%d parent_pid=%u\n",
            proc->pid, run_status, proc->parent ? proc->parent->pid : 0);
    tv_process* parent = proc->parent;
    tv_runtime* rt = (tv_runtime*)proc->core.runtime;

    /* a wait on a process's handle that a kill cut short: this process leaves its queue */
    tv_await_leave(proc);
    /* a select this process never finished: its packets, nodes and token go (tv_channel.c) */
    if (proc->inline_select_ctx.armed) tv_select_abandon(&proc->inline_select_ctx, proc);
    /* a `when` owner's end closes its mailbox and fails the askers it leaves (tv_mailbox.c) */
    if (atomic_load_explicit(&proc->owned_mb, memory_order_acquire)) tv_mb_owner_end(proc);
    /* an answer this process never took: the owner's export, or the channel reference, goes */
    if (atomic_exchange_explicit(&proc->ask_held, 2, memory_order_acq_rel) == 1 && rt)
        tv_chan_slots_drop(rt, &proc->ask_slot, 1);

    /* The starter has ended: what this process leaves goes to the nearest ancestor still alive,
     * where the starter's own heap went. An ended process keeps its parent until its last child
     * has ended, so the chain is safe to follow. */
    while (parent && ps_state(tv_ps_load(&parent->packed_state)) >= TV_PROC_DEAD)
        parent = parent->parent;

    tv_proc_settle_exit(proc, run_status != 0);
    tv_proc_detach_error_message(proc);
    if (proc->core.arena_parent_gc || proc->core.arena_pending_msg) tv_message_abort(&proc->core);

    if (!proc->parent && rt) {
        rt->root_result        = proc->result;
        rt->root_exit_status   = atomic_load_explicit(&proc->exit_status,
                                                       memory_order_relaxed);
        rt->root_error_code    = proc->error_code ? proc->error_code : TV_ERR_GENERIC;
        rt->root_result_is_ptr = proc->result_is_ptr;
        /* main returned: the program ends with its result; children still running or parked
         * are finalized by the teardown (the main loop reads this before it would park) */
        atomic_store_explicit(&rt->root_done, 1, memory_order_release);
    }

    if (proc->wrapper && proc->result_is_ptr) {
        atomic_store_explicit((_Atomic uint8_t*)&proc->wrapper->result_is_ptr,
                              proc->result_is_ptr, memory_order_relaxed);
        atomic_store_explicit((_Atomic uint8_t*)&proc->wrapper->result_is_null,
                              proc->result_is_null, memory_order_relaxed);
        atomic_store_explicit(
            (_Atomic uint64_t*)&proc->wrapper->result.u64,
            proc->result.u64, memory_order_release);
    }

    hc_execute_pg(proc, parent, rt);

    tv_notify_deliver_all(proc, rt);

    uint32_t   cached_pid    = proc->pid;
    uint32_t   cached_ppid   = proc->parent ? proc->parent->pid : UINT32_MAX;
    uint32_t   cached_pgen   = proc->parent ? proc->parent->pid_gen : 0;
    struct tv_worker* cached_worker = proc->core.current_worker;
    tv_process* real_parent  = proc->parent;
    uint8_t     cached_exit_status = atomic_load_explicit(
                    &proc->exit_status, memory_order_relaxed);

    int completion_pinned = 0;
    if (rt) {
        tv_pid_ref_inc(&rt->pid_table, cached_pid);
        completion_pinned = 1;
    }

    /* A handle-less child has no result destination or waiters. It still
     * marks itself dead under the completion pin before retiring its PID. */
    tv_deliver_result_info dr = {0};
    if (proc->wrapper) dr = tv_deliver_result(proc, parent);
    else tv_ps_mark_dead(&proc->packed_state);
    int had_awaiter    = dr.flags & 1;

    TV_DBG_HOT("[DBG][proc] completion pid=%u had_awaiter=%d\n",
            cached_pid, had_awaiter);
    (void)had_awaiter;

    hc_route_waiter(&dr, cached_worker);

    tv_pid_table_on_death(&rt->pid_table, cached_pid, cached_ppid,
                          cached_pgen, cached_exit_status);

    uint32_t prev_rc = atomic_fetch_or_explicit(&proc->child_refcount, TV_CHILD_DEAD,
                                                memory_order_acq_rel);
    if ((prev_rc & ~TV_CHILD_DEAD) == 0) {
        if (TV_UNLIKELY(atomic_load_explicit(&proc->core.adoption_queue, memory_order_relaxed) != NULL))
            tv_proc_forward_left(proc);
        if (real_parent) tv_process_release_parent(rt, cached_worker, real_parent);
        if (tv_ps_claim_destroy(&proc->packed_state)) {
            tv_process_destroy(rt, cached_worker, proc);
        } else {
            TV_STAT_INC(rt, destroy_claimed_contested);
        }
    }

    if (completion_pinned) {
        tv_pid_ref_dec_w(rt, cached_pid, cached_worker);
    }
}

/* A child can end between its parent's last look at its queue and the parent being marked ended.
 * What it left there goes on to the nearest ancestor still alive. Called when the last child of
 * an ended process is gone, so nothing more can arrive. */
__attribute__((cold, noinline))
static void tv_proc_forward_left(tv_process* proc) {
    tv_process* heir = proc->parent;
    while (heir && ps_state(tv_ps_load(&heir->packed_state)) >= TV_PROC_DEAD) heir = heir->parent;
    if (!heir) return;
    tv_pending_adopt_data* pd = atomic_exchange_explicit(&proc->core.adoption_queue, NULL,
                                                         memory_order_acquire);
    while (pd) {
        tv_pending_adopt_data* next = pd->next;
        tv_pending_adopt_data* head = atomic_load_explicit(&heir->core.adoption_queue,
                                                           memory_order_relaxed);
        do { pd->next = head; }
        while (!atomic_compare_exchange_weak_explicit(&heir->core.adoption_queue, &head, pd,
                                                      memory_order_release, memory_order_relaxed));
        pd = next;
    }
}

/* The last child of an ended process is gone: the process goes, and gives up its own parent,
 * which it kept for the children that outlived it. */
__attribute__((cold, noinline))
static void tv_proc_last_child_gone(tv_runtime* rt, struct tv_worker* worker, tv_process* parent) {
    for (;;) {
        tv_process* above = parent->parent;
        if (atomic_load_explicit(&parent->core.adoption_queue, memory_order_relaxed) != NULL)
            tv_proc_forward_left(parent);
        if (tv_ps_claim_destroy(&parent->packed_state)) {
            tv_process_destroy(rt, worker, parent);
        } else {
            TV_STAT_INC(rt, destroy_claimed_contested);
        }
        if (!above) return;
        if (atomic_fetch_sub_explicit(&above->child_refcount, 1, memory_order_acq_rel)
                != (TV_CHILD_DEAD | 1u)) return;
        parent = above;
    }
}

void tv_process_release_parent(tv_runtime* rt, struct tv_worker* worker,
                                tv_process* parent) {
    uint32_t prev = atomic_fetch_sub_explicit(&parent->child_refcount, 1,
                                               memory_order_acq_rel);
    TV_DBG_HOT("[DBG][proc] release_parent parent_pid=%u prev_child_rc=%u\n",
            parent->pid, prev);
    if (TV_UNLIKELY(prev == (TV_CHILD_DEAD | 1u)))
        tv_proc_last_child_gone(rt, worker, parent);
}


void tv_runtime_init(tv_runtime* rt, tv_loaded_program* prog,
                     uint32_t pid_capacity) {
    memset(rt, 0, sizeof(*rt));
    rt->program = prog;
    tv_pid_table_init(&rt->pid_table, pid_capacity);
    atomic_store_explicit(&rt->shutdown, 0, memory_order_relaxed);
    tv_mutex_init(&rt->drop_mutex);
    atomic_store_explicit(&rt->live_count, 0, memory_order_relaxed);
}

static void tv_runtime_reclaim_orphans(tv_runtime* rt) {
    tv_pending_adopt_data* pk = atomic_exchange_explicit(
        &rt->orphan_parked, NULL, memory_order_acquire);
    while (pk) {
        tv_pending_adopt_data* nx = pk->next;
        tv_pg_destroy_adopt_package(pk, rt);
        pk = nx;
    }
}

void tv_runtime_shutdown(tv_runtime* rt) {
    tv_runtime_reclaim_orphans(rt);
    tv_pid_table_destroy(&rt->pid_table);
    tv_drop_hooks_destroy(rt);
    TV_FREE(rt->shared_G);
    rt->shared_G = NULL;
    rt->program = NULL;
}

tv_runtime* tv_runtime_create(tv_loaded_program* prog,
                               uint32_t num_workers,
                               uint32_t max_io_threads,
                               uint32_t pid_capacity) {
    size_t rt_size = (sizeof(tv_runtime) + 63u) & ~(size_t)63u;
    tv_runtime* rt = TV_ALIGNED_ALLOC(64, rt_size);
    if (!rt) {
        fprintf(stderr, "FATAL: tv_runtime_create: aligned_alloc failed\n");
        abort();
    }
    memset(rt, 0, sizeof(tv_runtime));
    rt->program = prog;
    if (tv_program_add_owner_entries(prog) != 0) {     /* the owners SHARED_SPAWN starts */
        fprintf(stderr, "FATAL: tv_runtime_create: no room for the owner's entry\n");
        abort();
    }
    atomic_store_explicit(&rt->shutdown, 0, memory_order_relaxed);
    tv_mutex_init(&rt->drop_mutex);
    atomic_store_explicit(&rt->live_count, 0, memory_order_relaxed);


    tv_pid_table_init(&rt->pid_table, pid_capacity);

    tv_scheduler_init(&rt->scheduler, rt, num_workers);

    if (max_io_threads > 0) {
        rt->io_pool = tv_io_pool_init(max_io_threads, &rt->scheduler);
    } else {
        rt->io_pool = NULL;
    }

    tv_process* root = tv_process_create(rt, NULL,
                                          prog->entry_func_index);
    root->core.scheduler = (struct tv_scheduler*)&rt->scheduler;
    root->main_thread_affinity = 1;
    atomic_fetch_add_explicit(&rt->live_count, 1, memory_order_relaxed);

    rt->root_process = root;

    tvloader_join_ffi(prog);

    tv_runtime_set_args(rt, 0, NULL);

    return rt;
}

static tv_string* tv_arg_string_new(tv_gc* gc, const char* text) {
    const uint8_t* bytes = (const uint8_t*)text;
    uint64_t len = (uint64_t)strlen(text);
    int valid = tv_utf8_is_valid(bytes, len);
    uint64_t out_len = valid ? len : tv_utf8_repair_len(bytes, len);
    tv_string* str = (tv_string*)tv_gc_alloc_nogc(gc, sizeof(tv_string) + (size_t)out_len + 1,
                                                  TV_OBJ_STRING);
    if (!str) return NULL;
    str->data = (uint8_t*)(str + 1);
    if (valid) memcpy(str->data, bytes, (size_t)len);
    else tv_utf8_repair_into(str->data, bytes, len);
    str->len = out_len;
    str->char_count = out_len ? tv_utf8_codepoint_count(str->data, out_len) : 0;
    str->hash = 0;
    str->_ipad = 0;
    str->data[out_len] = '\0';
    return str;
}

void tv_runtime_set_args(tv_runtime* rt, int argc, char** argv) {
    if (argc <= 0 || !argv) { argc = 0; argv = NULL; }
    rt->user_argc = argc;
    rt->user_argv = argv;

    tv_process* root = rt->root_process;
    tv_loaded_function* entry = &rt->program->functions[rt->program->entry_func_index];
    if (!root || entry->num_params == 0) return;

    tv_gc* gc = root->core.gc;
    size_t data_size = (size_t)argc * sizeof(uintptr_t);
    tv_array* arr = (tv_array*)tv_gc_calloc_nogc(gc, sizeof(tv_array) + data_size, TV_OBJ_ARRAY_PTR);
    if (!arr) {
        fprintf(stderr, "FATAL: tv_runtime_set_args: no memory for the argument array\n");
        abort();
    }
    arr->len = (uint64_t)argc;
    arr->cap = (uint64_t)argc;
    arr->isptr = 1;
    arr->esize = sizeof(uintptr_t);
    arr->data = (uint8_t*)(arr + 1);
    uintptr_t* elems = (uintptr_t*)arr->data;
    for (int i = 0; i < argc; i++) {
        tv_string* s = tv_arg_string_new(gc, argv[i]);
        if (!s) {
            fprintf(stderr, "FATAL: tv_runtime_set_args: no memory for argument %d\n", i);
            abort();
        }
        elems[i] = (uintptr_t)s;
    }
    root->core.base[0].ptr = (uintptr_t)arr;
}

void tv_runtime_wait(tv_runtime* rt) {
    tv_scheduler_wait(&rt->scheduler);
#ifdef TV_DEBUG_STATS
    tv_runtime_dump_stats(rt);
#endif
}

#ifdef TV_DEBUG_STATS
void tv_runtime_set_stats_path(tv_runtime* rt, const char* tvbc_path) {
    size_t len = strlen(tvbc_path);
    char* path = TV_MALLOC(len + 7);
    if (path) {
        memcpy(path, tvbc_path, len);
        memcpy(path + len, ".stats", 7);
        rt->stats.stats_path = path;
    }
}

void tv_runtime_dump_stats(tv_runtime* rt) {
    const char* path = rt->stats.stats_path;
    if (!path) return;

    FILE* f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[stats] failed to write %s\n", path);
        return;
    }

#define DUMP(name) fprintf(f, #name " = %llu\n", \
    (unsigned long long)atomic_load_explicit(&rt->stats.name, memory_order_relaxed))
    DUMP(processes_spawned);
    DUMP(processes_destroyed);
    DUMP(channels_created);
    DUMP(channels_destroyed);
    DUMP(force_wakes);
    DUMP(destroy_claimed_contested);
    DUMP(wrappers_allocated);
    DUMP(wrappers_finalized);
    DUMP(error_msgs_transferred);
    DUMP(error_msgs_freed);
    DUMP(pg_finalizer_transfers);
    DUMP(mb_overflow_queued);
#undef DUMP

    fclose(f);
}
#endif

#ifdef TV_PROC_STATS
void tv_proc_cache_stats(tv_runtime* rt, uint32_t *hit, uint32_t *miss) {
    uint32_t h = 0, m = 0;
    tv_scheduler* sched = &rt->scheduler;
    for (uint32_t i = 0; i < sched->num_workers; i++) {
        h += sched->workers[i].proc_cache_hit;
        m += sched->workers[i].proc_cache_miss;
    }
    h += sched->main_proc_cache_hit;
    m += sched->main_proc_cache_miss;
    *hit = h;
    *miss = m;
}

void tv_spin_stats(tv_runtime* rt, uint64_t *entered, uint64_t *found,
                   uint64_t *exhausted, uint64_t *epoch_hits) {
    uint64_t e = 0, f = 0, x = 0, ep = 0;
    tv_scheduler* sched = &rt->scheduler;
    for (uint32_t i = 0; i < sched->num_workers; i++) {
        e  += sched->workers[i].spin_entered;
        f  += sched->workers[i].spin_found_work;
        x  += sched->workers[i].spin_exhausted;
        ep += sched->workers[i].spin_epoch_hits;
    }
    *entered = e;
    *found = f;
    *exhausted = x;
    *epoch_hits = ep;
}
#endif

void tv_runtime_destroy(tv_runtime* rt, int quick_shutdown) {
    if (rt->io_pool) {
        tv_io_pool_shutdown(rt->io_pool);
        rt->io_pool = NULL;
    }

#ifdef TVGC_ENABLE_STATS
    {
        size_t placed = 0, recycled = 0, in_use = 0, advised = 0, advise_failed = 0;
        tvgc_cage_stats(&placed, &recycled, &in_use);
        tvgc_cage_advise_stats(&advised, &advise_failed);
        fprintf(stderr, "[stats] cage: %zu placed / %zu recycled / %zu in use / "
                        "%zu advised (%zu failed)\n",
                placed, recycled, in_use, advised, advise_failed);
    }
#endif
#ifdef TV_PROC_STATS
    {
        uint32_t pc_hit, pc_miss;
        tv_proc_cache_stats(rt, &pc_hit, &pc_miss);
        fprintf(stderr, "[stats] proc_cache: %u hit / %u miss\n", pc_hit, pc_miss);
    }
    {
        uint64_t se, sf, sx, sep;
        tv_spin_stats(rt, &se, &sf, &sx, &sep);
        fprintf(stderr, "[stats] spin: entered=%llu found=%llu (%.1f%%) exhausted=%llu (%.1f%%) epoch_hits=%llu\n",
                (unsigned long long)se,
                (unsigned long long)sf, se > 0 ? 100.0 * sf / se : 0.0,
                (unsigned long long)sx, se > 0 ? 100.0 * sx / se : 0.0,
                (unsigned long long)sep);
    }
#endif

    tv_scheduler_destroy(&rt->scheduler);

    tv_runtime_reclaim_orphans(rt);
    tv_pid_table_destroy(&rt->pid_table);
    tv_drop_hooks_destroy(rt);
    TV_FREE(rt->shared_G);
    rt->shared_G = NULL;

    TV_FREE(rt);
}
