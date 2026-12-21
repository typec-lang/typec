/* Teardown with work still queued or parked must free every process struct.
 *
 * Three slots can still hold a process when the runtime goes down: a scheduler
 * queue (inbox, deque, global), a pid entry's deferred-destroy slot (the process
 * died while a foreign pid reference was held) and a live pid entry (the process is
 * parked on a channel). Each is swept by tv_scheduler_destroy or tv_pid_table_destroy.
 * Whether the sweep frees the struct is visible only to LeakSanitizer, so this test is
 * meant for an ASan tree built with -DTV_USE_MIMALLOC=OFF and run with
 * ASAN_OPTIONS=detect_leaks=1 (LeakSanitizer does not see mimalloc's heap).
 *
 *   typev_teardown_lsan_test        the queued and deferred cases; must report no leak
 *   typev_teardown_lsan_test live   the parked case; the channel and its ring are
 *                                   expected leaks, a process slab is not
 */
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_scheduler.h"
#include "../tv_channel.h"
#include "../tv_kill.h"
#include "../tv_export.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdatomic.h>

/* Exercise the private generation guard without adding production test hooks.
   This translation unit supplies process symbols instead of the archive object. */
#include "../tv_process.c"

static tv_loaded_program* make_program(void) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = 0;
    prog->num_strings = 1;
    prog->strings = calloc(1, sizeof(tv_loaded_string));
    assert(prog->strings);
    prog->strings[0].length = 4;
    prog->strings[0].data = (char*)"test";
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    tv_loaded_function* fn = &prog->functions[0];
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = 2;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = 1;
    fn->memory = calloc(2, sizeof(uint32_t));
    assert(fn->memory);
    memcpy(fn->memory, code, sizeof(code));
    fn->base = fn->memory;
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    tv_program_free_literals(prog);
    free(prog->functions[0].memory);
    free(prog->functions);
    free(prog->strings);
    free(prog);
}

/* owner exports an object; holder takes a foreign reference to it */
static void give_export_and_ref(tv_process* owner, tv_process* holder) {
    void* obj = tv_gc_alloc(owner->core.gc, 48, TV_OBJ_ARRAY);
    assert(obj);
    memset((char*)obj + 8, 0, 40);
    uint32_t eh = tv_export_alloc(&owner->export_table, obj);
    assert(eh != 0);
    tv_foreign_ref_add(holder, obj, owner->pid, eh);
}

static void set_state(tv_process* p, uint8_t state) {
    tv_packed_state_t ps = tv_ps_load(&p->packed_state);
    while (1) {
        tv_packed_state_t d = ps_set_state(ps, state);
        if (tv_ps_cas(&p->packed_state, &ps, d)) break;
    }
}

/* Three processes parked in the three scheduler queues; destroy without running. */
static int test_queued_at_destroy(void) {
    printf("Test 1: scheduler destroy frees queued processes\n");
    tv_loaded_program* prog = make_program();
    tv_runtime rt;
    tv_runtime_init(&rt, prog, 256);
    tv_scheduler_init(&rt.scheduler, &rt, 2);

    tv_process* in_inbox  = tv_process_create(&rt, NULL, 0);
    tv_process* in_deque  = tv_process_create(&rt, NULL, 0);
    tv_process* in_global = tv_process_create(&rt, NULL, 0);
    assert(in_inbox && in_deque && in_global);

    tv_worker* w0 = &rt.scheduler.workers[0];
    tv_worker* w1 = &rt.scheduler.workers[1];

    /* what a process owns outright must go with it: an export table on one,
       a foreign reference to that export on another */
    give_export_and_ref(in_deque, in_global);

    in_inbox->sched_next = NULL;
    atomic_store_explicit(&w0->inject_head, in_inbox, memory_order_release);

    tv_deque_push(&w1->local_deque, in_deque);

    in_global->sched_next = NULL;
    rt.scheduler.global_head = in_global;
    rt.scheduler.global_tail = in_global;
    rt.scheduler.global_count = 1;

    tv_scheduler_destroy(&rt.scheduler);
    tv_runtime_shutdown(&rt);
    free_program(prog);
    printf("  PASSED (LeakSanitizer decides)\n");
    return 0;
}

/* A process dies while a foreign pid reference is held: its free is deferred into the
 * pid entry; the runtime goes down with the reference still held. */
static int test_deferred_destroy_slot(void) {
    printf("Test 2: pid table destroy frees the deferred-destroy slot\n");
    tv_loaded_program* prog = make_program();
    tv_runtime rt;
    tv_runtime_init(&rt, prog, 256);

    /* Leave slot zero live so the deferred process occupies a scattered
     * slot beyond the count of fresh allocations at shutdown. */
    if (!tv_process_create(&rt, NULL, 0)) abort();
    tv_process* p = tv_process_create(&rt, NULL, 0);
    assert(p);
    uint32_t pid = p->pid;
    if (tv_pid_table_get_ref(&rt.pid_table, pid) != p) {
        printf("  FAILED: could not pin the live process\n");
        tv_runtime_shutdown(&rt);
        free_program(prog);
        return 1;
    }

    /* Keep an independent reference so we can observe the finalizer
     * detaching this table even on platforms without LeakSanitizer. */
    tv_export_table_init(&p->export_table);
    tv_export_control* witness = tv_export_control_acquire(&p->export_table);
    if (!witness) abort();

    set_state(p, TV_PROC_RUNNING);
    tv_proc_kill(p, 1, &rt);
    set_state(p, TV_PROC_DEAD);
    tv_process_destroy(&rt, NULL, p);

    tv_process* pending = atomic_load_explicit(
        &rt.pid_table.entries[pid].pending_destroy_proc, memory_order_acquire);
    int failed = 0;
    if (pending != p) {
        printf("  FAILED: the destroy was not deferred (slot %p, proc %p)\n",
               (void*)pending, (void*)p);
        failed = 1;
    }

    if (!atomic_load_explicit(&witness->current_table, memory_order_acquire)) failed = 1;
    tv_runtime_shutdown(&rt);
    if (atomic_load_explicit(&witness->current_table, memory_order_acquire)) {
        printf("  FAILED: deferred process survived PID table teardown\n");
        failed = 1;
    }
    tv_export_control_release(witness);
    free_program(prog);
    if (!failed) printf("  PASSED\n");
    return failed;
}

/* A process parked on a channel receive when the runtime goes down. The sweep frees
 * the process struct; the channel is not the sweep's to free and stays reported. */
static int test_live_slot(void) {
    printf("Test 3: pid table destroy frees a parked process's struct\n");
    tv_loaded_program* prog = make_program();
    tv_runtime rt;
    tv_runtime_init(&rt, prog, 256);

    tv_process* receiver = tv_process_create(&rt, NULL, 0);
    assert(receiver);
    set_state(receiver, TV_PROC_RUNNING);

    tv_process* other = tv_process_create(&rt, NULL, 0);
    assert(other);
    give_export_and_ref(receiver, other);

    tv_channel* ch = tv_channel_create(1);
    int rc = tv_channel_recv(ch, receiver, 0, 1);
    int failed = 0;
    if (rc != TV_CHAN_BLOCKED) {
        printf("  FAILED: recv on an empty channel did not park (rc %d)\n", rc);
        failed = 1;
    }

    tv_runtime_shutdown(&rt);
    free_program(prog);
    if (!failed) printf("  PASSED (LeakSanitizer decides; the channel is the expected leak)\n");
    return failed;
}

/* A dead parent still held by a live child must remain discoverable at teardown. */
static int test_dead_parent_with_live_child(void) {
    printf("Test 4: dead parent remains registered until its child releases it\n");
    tv_loaded_program* prog = make_program();
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 16);
    tv_process* parent = rt->root_process;
    tv_process* child = tv_process_create(rt, parent, 0);
    assert(parent && child);
    uint32_t pid = parent->pid, generation = parent->pid_gen;
    set_state(parent, TV_PROC_RUNNING);
    handle_completion(parent, TV_RUN_OK);
    int failed = 0;
    if (atomic_load_explicit(&parent->child_refcount, memory_order_acquire)
            != (TV_CHILD_DEAD | 1u)) {
        printf("  FAILED: parent did not retain its live-child hold\n");
        failed = 1;
    }
    if (tv_pid_lookup_exact_live(&rt->pid_table, pid) != NULL ||
        tv_pid_table_get_ref(&rt->pid_table, pid) != NULL) {
        printf("  FAILED: dead parent remains visible to live lookup\n");
        failed = 1;
    }
    tv_pid_entry_maybe_recycle(&rt->pid_table, pid);
    if (atomic_load_explicit(&rt->pid_table.entries[pid].proc, memory_order_acquire) != parent ||
        atomic_load_explicit(&rt->pid_table.entries[pid].alloc_gen, memory_order_acquire) != generation) {
        printf("  FAILED: child-held parent lost its teardown registry entry\n");
        failed = 1;
    }
    tv_process* unrelated = tv_process_create(rt, NULL, 0);
    assert(unrelated);
    if (unrelated->pid == pid) {
        printf("  FAILED: child-held parent's pid was reused prematurely\n");
        failed = 1;
    }
    tv_runtime_destroy(rt, 1);
    free_program(prog);
    if (!failed) printf("  PASSED (LeakSanitizer decides reclamation)\n");
    return failed;
}


static int test_last_child_completion(void) {
    printf("Test 5: last child completion reclaims and recycles its dead parent\n");
    tv_loaded_program* prog = make_program();
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 2);
    tv_process* parent = rt->root_process;
    tv_process* child = tv_process_create(rt, parent, 0);
    assert(parent && child);
    uint32_t ppid = parent->pid, cpid = child->pid;
    uint32_t pgen = parent->pid_gen, cgen = child->pid_gen;
    set_state(parent, TV_PROC_RUNNING);
    handle_completion(parent, TV_RUN_OK);
    set_state(child, TV_PROC_RUNNING);
    handle_completion(child, TV_RUN_OK);
    int failed = 0;
    if (atomic_load(&rt->pid_table.entries[ppid].proc) != NULL ||
        atomic_load(&rt->pid_table.entries[cpid].proc) != NULL ||
        atomic_load(&rt->pid_table.entries[ppid].pending_destroy_proc) != NULL ||
        atomic_load(&rt->pid_table.entries[cpid].pending_destroy_proc) != NULL ||
        atomic_load(&rt->pid_table.entries[ppid].alloc_gen) == pgen ||
        atomic_load(&rt->pid_table.entries[cpid].alloc_gen) == cgen ||
        atomic_load(&rt->pid_table.free_count) != 2) {
        printf("  FAILED: completed child or parent still occupies its pid slot\n");
        failed = 1;
    }
    tv_runtime_destroy(rt, 1);
    free_program(prog);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_nested_dead_ancestors(void) {
    printf("Test 6: teardown discovers dead ancestors held by surviving descendants\n");
    tv_loaded_program* prog = make_program();
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 8);
    tv_process* root = rt->root_process;
    tv_process* middle = tv_process_create(rt, root, 0);
    tv_process* sibling = tv_process_create(rt, root, 0);
    tv_process* leaf = tv_process_create(rt, middle, 0);
    assert(root && middle && sibling && leaf);
    uint32_t rpid = root->pid, mpid = middle->pid;
    set_state(root, TV_PROC_RUNNING);
    handle_completion(root, TV_RUN_OK);
    set_state(middle, TV_PROC_RUNNING);
    handle_completion(middle, TV_RUN_OK);
    int failed = 0;
    /* Middle keeps its hold on root until leaf ends, so leaf can reach a living
       ancestor through it; sibling holds root too, and leaf holds middle. */
    if (atomic_load(&root->child_refcount) != (TV_CHILD_DEAD | 2u) ||
        atomic_load(&middle->child_refcount) != (TV_CHILD_DEAD | 1u) ||
        atomic_load(&rt->pid_table.entries[rpid].proc) != root ||
        atomic_load(&rt->pid_table.entries[mpid].proc) != middle ||
        tv_pid_lookup_exact_live(&rt->pid_table, rpid) != NULL ||
        tv_pid_lookup_exact_live(&rt->pid_table, mpid) != NULL) {
        printf("  FAILED: dead ancestor registry or live-lookup contract lost\n");
        failed = 1;
    }
    tv_runtime_destroy(rt, 1);
    free_program(prog);
    if (!failed) printf("  PASSED (LeakSanitizer decides reclamation)\n");
    return failed;
}

/* Match the abbreviated PROC_RUN_AWAIT teardown order. Actual bytecode execution
   is covered separately by the interpreter/ASM integration suite. */
static int test_repeated_abbreviated_completion(void) {
    printf("Test 7: abbreviated completion reuses one child slot repeatedly\n");
    tv_loaded_program* prog = make_program();
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 2);
    tv_process* parent = rt->root_process;
    int failed = 0;
    for (unsigned i = 0; i < 128; ++i) {
        tv_process* child = tv_process_create(rt, parent, 0);
        if (!child) {
            printf("  FAILED: child allocation exhausted the two-slot table\n");
            failed = 1;
            break;
        }
        uint32_t pid = child->pid, gen = child->pid_gen;
        tv_ps_dispatch(&child->packed_state);
        tv_ps_mark_dead(&child->packed_state);
        tv_pid_table_on_death(&rt->pid_table, pid, parent->pid,
                             parent->pid_gen, 0);
        tv_pid_entry_maybe_recycle(&rt->pid_table, pid);
        if (atomic_load(&rt->pid_table.entries[pid].alloc_gen) != gen) {
            printf("  FAILED: abbreviated completion recycled before destruction\n");
            failed = 1;
        }
        tv_process_release_parent(rt, NULL, parent);
        if (!tv_ps_claim_destroy(&child->packed_state)) abort();
        tv_process_destroy(rt, NULL, child);
        if (atomic_load(&rt->pid_table.free_count) != 1 ||
            atomic_load(&rt->pid_table.entries[pid].alloc_gen) == gen ||
            atomic_load(&parent->child_refcount) != 0) {
            printf("  FAILED: destruction did not retry child recycling\n");
            failed = 1;
            break;
        }
    }
    tv_runtime_destroy(rt, 1);
    free_program(prog);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_stale_generation_retry(void) {
    printf("Test 8: a delayed recycler cannot recycle a newer dead generation\n");
    tv_pid_table table;
    tv_pid_table_init(&table, 1);
    tv_process old_proc = {0}, new_proc = {0};
    uint32_t pid = tv_pid_table_alloc(&table, &old_proc);
    uint32_t old_gen = old_proc.pid_gen;
    tv_pid_table_on_death(&table, pid, UINT32_MAX, 0, 0);
    tv_pid_table_forget(&table, &old_proc);
    tv_pid_entry_maybe_recycle(&table, pid);
    uint32_t new_pid = tv_pid_table_alloc(&table, &new_proc);
    uint32_t new_gen = new_proc.pid_gen;
    tv_pid_table_on_death(&table, new_pid, UINT32_MAX, 0, 0);
    tv_pid_table_forget(&table, &new_proc);
    /* A new generation is now otherwise eligible: generation is the only
       reason the delayed old-generation attempt must be refused. */
    tv_pid_entry_maybe_recycle_generation(&table, pid, old_gen);
    int failed = 0;
    if (new_pid != pid || old_gen == new_gen ||
        atomic_load(&table.entries[pid].alloc_gen) != new_gen ||
        atomic_load(&table.entries[pid].redirect_to) != UINT32_MAX ||
        atomic_load(&table.free_count) != 0) {
        printf("  FAILED: stale recycler changed the replacement generation\n");
        failed = 1;
    }
    tv_pid_entry_maybe_recycle_generation(&table, pid, new_gen);
    if (atomic_load(&table.free_count) != 1) {
        printf("  FAILED: matching-generation recycler could not reclaim slot\n");
        failed = 1;
    }
    tv_pid_table_destroy(&table);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static void* start_workers_elsewhere(void* arg) {
    tv_scheduler_start_workers((tv_scheduler*)arg);
    return NULL;
}

static int test_start_races_destroy(void) {
    printf("Test 9: workers started by another thread while the scheduler is destroyed\n");
    tv_worker* main_like = calloc(1, sizeof *main_like);
    if (!main_like || tv_io_backend_init(&main_like->io, 0) != 0) abort();
    for (unsigned round = 0; round < 300; round++) {
        tv_loaded_program* prog = make_program();
        tv_runtime rt;
        tv_runtime_init(&rt, prog, 256);
        tv_scheduler_init(&rt.scheduler, &rt, 4);
        tv_thread_t starter;
        if (tv_thread_create(&starter, start_workers_elsewhere, &rt.scheduler, 0) != 0) abort();
        for (unsigned y = 0; y < round % 4; y++) tv_thread_yield();
        tv_scheduler_destroy(&rt.scheduler);
        tv_thread_join(starter, NULL);
        uint32_t state = atomic_load(&rt.scheduler.workers_started);
        if (state != TV_WORKERS_STARTED && state != TV_WORKERS_CLOSED) {
            printf("  FAILED: start state %u after destroy\n", state);
            return 1;
        }
        tv_runtime_shutdown(&rt);
        free_program(prog);
    }
    tv_io_backend_destroy(&main_like->io);
    free(main_like);
    printf("  PASSED\n");
    return 0;
}

int main(int argc, char** argv) {
    printf("=== Teardown under LeakSanitizer ===\n");
    int failed = 0;
    if (argc > 1 && strcmp(argv[1], "live") == 0) {
        failed |= test_live_slot();
    } else {
        failed |= test_queued_at_destroy();
        failed |= test_deferred_destroy_slot();
        failed |= test_dead_parent_with_live_child();
        failed |= test_last_child_completion();
        failed |= test_nested_dead_ancestors();
        failed |= test_repeated_abbreviated_completion();
        failed |= test_stale_generation_retry();
        failed |= test_start_races_destroy();
    }
    printf(failed ? "FAILED\n" : "ALL PASSED\n");
    return failed;
}
