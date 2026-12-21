
#ifndef TV_ADOPT_H
#define TV_ADOPT_H

#include "typev.h"
#include "tv_malloc.h"
#include "tvgc.h"
#include "tv_process.h"
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

__attribute__((noinline, cold)) static void tv_check_pending_adoption_slow(tv_core* core) {
    /* A child return belongs to the process heap, never to an active outgoing
     * message. Leave the queue intact until the builder restores that heap. */
    if (core->arena_parent_gc) return;

    tv_pending_adopt_data* chain = atomic_exchange_explicit(
        &core->adoption_queue, NULL, memory_order_acquire);
    while (chain) {
        tv_pending_adopt_data* next = chain->next;
        void* result = chain->result_ptr;
        void* wrapper = chain->wrapper;

        if (chain->chan_refs) {
            if (core->owner_process)
                tv_proc_chan_take((tv_process*)core->owner_process, chain->chan_refs);
            else
                tv_chan_refs_release(chain->chan_refs, (struct tv_runtime*)core->runtime);
            chain->chan_refs = NULL;
        }

        if (chain->adopted_export_tables_count > 0 && core->owner_process) {
            tv_process* proc = (tv_process*)core->owner_process;
            uint32_t need = proc->num_adopted_exports +
                            chain->adopted_export_tables_count;
            if (need > proc->cap_adopted_exports) {
                uint32_t new_cap = need * 2;
                if (new_cap < 4) new_cap = 4;
                proc->adopted_exports = TV_REALLOC(proc->adopted_exports,
                                                 new_cap * sizeof(tv_export_table*));
                proc->cap_adopted_exports = new_cap;
            }
            memcpy(&proc->adopted_exports[proc->num_adopted_exports],
                   chain->adopted_export_tables,
                   chain->adopted_export_tables_count * sizeof(tv_export_table*));
            proc->num_adopted_exports = need;
            proc->features |= TV_FEAT_HAS_ADOPTED_ETS;
            TV_FREE(chain->adopted_export_tables);
            chain->adopted_export_tables = NULL;
            chain->adopted_export_tables_count = 0;
        }

        if (chain->migrated_refs_count > 0) {
            if (core->owner_process) {
                tv_foreign_ref_adopt((tv_process*)core->owner_process,
                                     chain->migrated_refs,
                                     chain->migrated_refs_count);
            } else {
                struct tv_runtime* rt = (struct tv_runtime*)core->runtime;
                for (uint32_t i = 0; rt && i < chain->migrated_refs_count; i++)
                    tv_pid_ref_dec(rt, chain->migrated_refs[i].owner_pid);
            }
            TV_FREE(chain->migrated_refs);
            chain->migrated_refs = NULL;
            chain->migrated_refs_count = 0;
        }

        tv_gc_adopt_from_package(core->gc, chain);

        if (result && core->gc->state != TVGC_STATE_PAUSE)
            tvgc_mark_object(core->gc, result);

        if (result && wrapper)
            tv_gc_write_barrier_ptr_fn(core->gc, wrapper, result);

        chain = next;
    }
}

/* Every channel operation and every fallback step asks this; almost always the queue is empty. */
static inline void tv_check_pending_adoption(tv_core* core) {
    if (__builtin_expect(atomic_load_explicit(&core->adoption_queue, memory_order_relaxed) != NULL, 0))
        tv_check_pending_adoption_slow(core);
}

#endif
