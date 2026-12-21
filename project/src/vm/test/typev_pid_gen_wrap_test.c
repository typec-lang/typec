#include "../tv_process.h"
#include "../tv_runtime.h"
#include "../tv_channel.h"
#include "../tv_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

static int failed;

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "  FAIL: %s (line %d)\n", #c, __LINE__); failed++; } } while (0)

static tv_process* fake_process(void) {
    tv_process* p = calloc(1, sizeof(tv_process));
    if (!p) abort();
    return p;
}

/* One life of a pid: the process dies with no parent, its entry is forgotten and recycled. */
static void end_life(tv_pid_table* t, tv_process* p) {
    tv_pid_table_on_death(t, p->pid, p->pid, p->pid_gen, 0);
    tv_pid_table_forget(t, p);
    tv_pid_entry_maybe_recycle(t, p->pid);
}

#ifndef TV_TEST_INBOX_GEN_BITS
#define TV_TEST_INBOX_GEN_BITS 4
#endif

typedef struct {
    tv_channel* ch;
    tv_process* reader;
    _Atomic int ready;
    int accepted;
} inbox_attempt;

static void* claim_inbox(void* arg) {
    inbox_attempt* attempt = arg;
    atomic_store(&attempt->ready, 1);
    while (atomic_load(&attempt->ready) == 1) tv_thread_yield();
    attempt->accepted = tv_mb_consumer_ok(attempt->ch, attempt->reader);
    return NULL;
}

static void competing_claims(tv_process* a, tv_process* b) {
    tv_channel ch = {0};
    tv_mailbox mb = {0};
    ch.mb = &mb;
    tv_fastlock_init(&ch.lock);
    inbox_attempt attempt = { .ch = &ch, .reader = b };
    tv_thread_t thread;
    if (tv_thread_create(&thread, claim_inbox, &attempt, 0) != 0) abort();
    while (!atomic_load(&attempt.ready)) tv_thread_yield();
    atomic_store(&attempt.ready, 2);
    int accepted = tv_mb_consumer_ok(&ch, a);
    tv_thread_join(thread, NULL);
    CHECK(accepted + attempt.accepted == 1);
    CHECK(tv_mb_consumer_ok(&ch, a) == accepted);
    CHECK(tv_mb_consumer_ok(&ch, b) == attempt.accepted);
    tv_fastlock_destroy(&ch.lock);
}

static void inbox_reuse(void) {
    enum { bits = TV_TEST_INBOX_GEN_BITS };
    _Static_assert(bits >= 2 && bits <= 16, "short test generation");
    tv_runtime* rt = calloc(1, sizeof *rt);
    if (!rt) abort();
    tv_pid_table* t = &rt->pid_table;
    tv_pid_table_init(t, 2);
    atomic_store(&t->entries[1].guard_generation, t->public_rows - 2);
    tv_channel ch = {0};
    tv_mailbox mb = {0};
    ch.mb = &mb;
    tv_fastlock_init(&ch.lock);
    tv_process* a = fake_process();
    tv_process* b = fake_process();
    a->core.runtime = b->core.runtime = rt;
    a->pid = tv_pid_table_alloc(t, a);
    b->pid = tv_pid_table_alloc(t, b);
    /* Even repeated failures must leave both counters alone. The
     * following reuse loop then exercises the same exhausted table. */
    tv_process* refused = fake_process();
    uint64_t before = atomic_load(&t->entries[0].guard_generation);
    for (int i = 0; i < 32; ++i)
        CHECK(tv_pid_table_alloc(t, refused) == TV_PID_NONE);
    CHECK(atomic_load(&t->next_pid) == t->capacity);
    CHECK(atomic_load(&t->entries[0].guard_generation) == before);
    free(refused);

    uint32_t slot = a->pid;
    uint32_t gen = a->pid_gen;
    CHECK(tv_mb_consumer_ok(&ch, a));
    uint64_t first = atomic_load(&mb.consumer);
    CHECK(first != 0);
    CHECK(!tv_mb_consumer_ok(&ch, b));

    tv_channel other = {0};
    tv_mailbox occupied = {0};
    other.mb = &occupied;
    tv_fastlock_init(&other.lock);
    CHECK(tv_mb_consumer_ok(&other, b));
    for (unsigned i = 0; i < (1u << (bits - 1)); i++) {
        end_life(t, a);
        a->pid = tv_pid_table_alloc(t, a);
        CHECK(a->pid == slot);
        a->pid_gen &= (1u << bits) - 1;
        atomic_store(&t->entries[slot].alloc_gen, a->pid_gen);
    }
    CHECK(a->pid_gen == gen);
    CHECK(!tv_mb_consumer_ok(&other, a));
    CHECK(atomic_load(&mb.consumer) == first);
    CHECK(tv_mb_consumer_ok(&ch, a));
    CHECK(atomic_load(&mb.consumer) != first);
    CHECK(!tv_mb_consumer_ok(&ch, b));

    end_life(t, a);
    a->pid = tv_pid_table_alloc(t, a);
    CHECK(a->pid == slot);
    CHECK(tv_mb_consumer_ok(&ch, b));
    CHECK(!tv_mb_consumer_ok(&ch, a));
    end_life(t, b);
    a->pid_gen = gen | (UINT32_C(1) << 31);
    atomic_store(&t->entries[slot].alloc_gen, a->pid_gen);
    CHECK(tv_mb_consumer_ok(&ch, a));
    CHECK(atomic_load(&mb.consumer) != first);
    b->pid = tv_pid_table_alloc(t, b);
    CHECK(b->public_pid == t->public_base + 2 * (t->public_rows - 1) + 1);
    CHECK(!tv_mb_consumer_ok(&ch, b));
    competing_claims(a, b);
    tv_fastlock_destroy(&other.lock);
    tv_fastlock_destroy(&ch.lock);
    end_life(t, a);
    end_life(t, b);
    tv_pid_table_destroy(t);
    free(a);
    free(b);
    free(rt);
}

typedef struct {
    tv_runtime* rt;
    _Atomic int stop;
    _Atomic uint32_t pins;
    _Atomic int mismatch;
} pin_race;

static void* pin_repeatedly(void* arg) {
    pin_race* race = arg;
    tv_pid_table* t = &race->rt->pid_table;
    while (!atomic_load(&race->stop)) {
        tv_process* p = tv_pid_table_get_ref(t, 0);
        if (!p) {
            tv_thread_yield();
            continue;
        }
        uint32_t gen = p->pid_gen;
        atomic_fetch_add(&race->pins, 1);
        tv_thread_yield();
        if (p->pid_gen != gen || tv_pid_recycled(t, 0, gen))
            atomic_store(&race->mismatch, 1);
        tv_pid_ref_dec(race->rt, 0);
    }
    return NULL;
}

static void wait_for_change(_Atomic uint32_t* counter, uint32_t before) {
    uint64_t start = tv_now_ns();
    while (atomic_load(counter) == before) {
        if (tv_now_ns() - start > 10000000000ull) {
            fprintf(stderr, "  FAIL: timed out waiting for PID pin or reuse\n");
            abort();
        }
        tv_thread_yield();
    }
}

static void concurrent_pins(void) {
    tv_runtime* rt = calloc(1, sizeof *rt);
    if (!rt) abort();
    tv_pid_table* t = &rt->pid_table;
    tv_pid_table_init(t, 1);
    tv_process* p = fake_process();
    pin_race race = { .rt = rt };
    tv_thread_t readers[3];
    CHECK(!tv_pid_table_get_ref(t, 0));
    CHECK(!tv_pid_table_get_ref(t, TV_PID_NONE));
    CHECK(tv_pid_table_alloc(t, p) == 0);
    /* A lookup must make progress while another thread holds free_lock. */
    tv_mutex_lock(&t->free_lock);
    for (unsigned i = 0; i < 3; i++)
        if (tv_thread_create(&readers[i], pin_repeatedly, &race, 0)) abort();
    wait_for_change(&race.pins, 0);
    tv_mutex_unlock(&t->free_lock);

    for (unsigned i = 0; i < 1000; i++) {
        /* Reuse the same pointer as well as the same slot. Every incarnation
         * must be observed by a reader before it can end. */
        wait_for_change(&race.pins, atomic_load(&race.pins));
        tv_pid_table_on_death(t, 0, 0, p->pid_gen, 0);
        CHECK(!tv_pid_table_get_ref(t, 0));
        tv_pid_table_forget(t, p);
        tv_pid_entry_maybe_recycle(t, 0);
        wait_for_change(&t->free_count, 0);
        CHECK(atomic_load(&t->entries[0].refcount) == 0);
        CHECK(!tv_pid_table_get_ref(t, 0));
        CHECK(tv_pid_table_alloc(t, p) == 0);
    }
    atomic_store(&race.stop, 1);
    for (unsigned i = 0; i < 3; i++) tv_thread_join(readers[i], NULL);
    CHECK(!atomic_load(&race.mismatch));
    end_life(t, p);
    CHECK(atomic_load(&t->free_count) == 1);
    tv_pid_table_destroy(t);
    free(p);
    free(rt);
}

static void stale_pin_on_free_entry(void) {
    tv_runtime* rt = calloc(1, sizeof *rt);
    if (!rt) abort();
    tv_pid_table* t = &rt->pid_table;
    tv_pid_table_init(t, 1);
    tv_process* p = fake_process();
    p->pid = tv_pid_table_alloc(t, p);
    end_life(t, p);
    CHECK(atomic_load(&t->free_count) == 1);
    tv_pid_ref_inc(t, 0);
    p->pid = tv_pid_table_alloc(t, p);
    CHECK(p->pid == 0);
    tv_pid_ref_dec(rt, 0);
    CHECK(atomic_load(&t->entries[0].refcount) == 1);
    CHECK(tv_pid_table_get_ref(t, 0) == p);
    tv_pid_ref_dec(rt, 0);
    CHECK(atomic_load(&t->entries[0].refcount) == 1);
    end_life(t, p);
    CHECK(atomic_load(&t->entries[0].refcount) == 0);
    CHECK(atomic_load(&t->free_count) == 1);
    tv_pid_table_destroy(t);
    free(p);
    free(rt);
}

static void spare_chain_reclaimed(void) {
    enum { cap = 80 };
    tv_runtime* rt = calloc(1, sizeof *rt);
    tv_scheduler* sched = calloc(1, sizeof *sched);
    tv_worker* w = calloc(2, sizeof *w);
    if (!rt || !sched || !w) abort();
    sched->workers = w;
    sched->num_workers = 2;
    w[0].scheduler = sched;
    w[1].scheduler = sched;
    tv_pid_table* t = &rt->pid_table;
    tv_pid_table_init(t, cap);
    tv_process* p[cap];
    unsigned char seen[cap] = {0};
    uint64_t first = t->public_base;
    for (unsigned i = 0; i < cap; i++) {
        p[i] = fake_process();
        p[i]->pid = tv_pid_table_alloc(t, p[i]);
        if (p[i]->pid >= cap || seen[p[i]->pid]) abort();
        seen[p[i]->pid] = 1;
        CHECK(p[i]->public_pid == first + i);
    }
    for (unsigned i = 0; i < cap; i++) end_life(t, p[i]);
    CHECK(atomic_load(&t->free_count) == cap);

    p[0]->pid = tv_pid_table_alloc_w(t, p[0], &w[0]);
    CHECK(p[0]->pid != TV_PID_NONE);
    CHECK(atomic_load(&w[0].pid_spare) != 0);
    CHECK(atomic_load(&t->free_count) == 0);
    unsigned kept = w[0].pid_mag_n;
    CHECK(kept > 0 && kept < cap - 1);

    unsigned got = 0;
    for (unsigned i = 1; i < cap; i++) {
        uint32_t pid = tv_pid_table_alloc_w(t, p[i], &w[1]);
        if (pid == TV_PID_NONE) break;
        p[i]->pid = pid;
        got++;
    }
    CHECK(atomic_load(&w[0].pid_spare) == 0);
    CHECK(got == cap - 1 - kept);

    for (unsigned i = 0; i <= got; i++) end_life(t, p[i]);
    tv_pid_table_destroy(t);
    for (unsigned i = 0; i < cap; i++) free(p[i]);
    free(w);
    free(sched);
    free(rt);
}

typedef struct {
    tv_pid_table* t;
    tv_worker* w;
    tv_process* p;
    _Atomic uint32_t started;
    uint32_t pid;
} spare_taker;

static void* take_from_full_table(void* arg) {
    spare_taker* a = arg;
    atomic_store(&a->started, 1);
    a->pid = tv_pid_table_alloc_w(a->t, a->p, a->w);
    return NULL;
}

static void spare_chain_being_moved(void) {
    enum { cap = 80 };
    tv_runtime* rt = calloc(1, sizeof *rt);
    tv_scheduler* sched = calloc(1, sizeof *sched);
    tv_worker* w = calloc(2, sizeof *w);
    if (!rt || !sched || !w) abort();
    sched->workers = w;
    sched->num_workers = 2;
    w[0].scheduler = sched;
    w[1].scheduler = sched;
    tv_pid_table* t = &rt->pid_table;
    tv_pid_table_init(t, cap);
    tv_process* p[cap];
    for (unsigned i = 0; i < cap; i++) {
        p[i] = fake_process();
        p[i]->pid = tv_pid_table_alloc(t, p[i]);
    }
    for (unsigned i = 0; i < cap; i++) end_life(t, p[i]);

    p[0]->pid = tv_pid_table_alloc_w(t, p[0], &w[0]);
    uint32_t chain = atomic_exchange(&w[0].pid_spare, UINT32_MAX);
    CHECK(chain != 0 && chain != UINT32_MAX);

    spare_taker a = { .t = t, .w = &w[1], .p = p[1], .pid = TV_PID_NONE };
    tv_thread_t thread;
    if (tv_thread_create(&thread, take_from_full_table, &a, 0) != 0) abort();
    wait_for_change(&a.started, 0);
    uint64_t start = tv_now_ns();
    while (tv_now_ns() - start < 20000000ull) tv_thread_yield();
    atomic_store(&w[0].pid_spare, chain);
    tv_thread_join(thread, NULL);
    CHECK(a.pid != TV_PID_NONE);
    CHECK(a.pid != p[0]->pid);

    end_life(t, p[0]);
    if (a.pid != TV_PID_NONE) {
        p[1]->pid = a.pid;
        end_life(t, p[1]);
    }
    tv_pid_table_destroy(t);
    for (unsigned i = 0; i < cap; i++) free(p[i]);
    free(w);
    free(sched);
    free(rt);
}

#ifdef TV_CHAOS_HOOKS
#include "../tv_chaos.h"

static tv_pid_table* probe_table;
static tv_process* probe_proc;
static int probe_stage;

static void claim_with_old_generation(int point) {
    if (point == TV_PROBE_RECYCLE_READ_DEAD && probe_stage == 0) {
        probe_stage = 1;
        tv_pid_entry_maybe_recycle(probe_table, 0);
        probe_proc->pid = tv_pid_table_alloc(probe_table, probe_proc);
        tv_pid_table_on_death(probe_table, 0, 0, probe_proc->pid_gen, 0);
        tv_pid_table_forget(probe_table, probe_proc);
        probe_stage = 2;
    } else if (point == TV_PROBE_RECYCLE_CLAIMED && probe_stage == 2) {
        probe_stage = 3;
        tv_pid_entry_maybe_recycle(probe_table, 0);
        probe_stage = 4;
    }
}

static void recycle_claim_given_back(void) {
    tv_pid_table t;
    tv_pid_table_init(&t, 1);
    tv_process* p = fake_process();
    p->pid = tv_pid_table_alloc(&t, p);
    tv_pid_table_on_death(&t, 0, 0, p->pid_gen, 0);
    tv_pid_table_forget(&t, p);
    probe_table = &t;
    probe_proc = p;
    probe_stage = 0;
    tv_chaos_probe = claim_with_old_generation;
    tv_pid_entry_maybe_recycle(&t, 0);
    tv_chaos_probe = NULL;
    CHECK(probe_stage == 4);
    CHECK(atomic_load(&t.free_count) == 1);
    CHECK(tv_pid_table_alloc(&t, p) == 0);
    end_life(&t, p);
    tv_pid_table_destroy(&t);
    free(p);
}
#endif

/* Cross two complete blocks and a partial tail. Recycled slots must
 * bypass the fresh allocator even when the table has unused capacity. */
static void fresh_and_recycled_slots(void) {
    enum { capacity = 519 };
    tv_pid_table t;
    tv_pid_table_init(&t, capacity);
    tv_process* procs[capacity];
    unsigned char seen[capacity] = {0};
    uint64_t first = t.public_base;
    for (uint32_t i = 0; i < capacity; ++i) {
        tv_process* p = procs[i] = fake_process();
        uint32_t pid = p->pid = tv_pid_table_alloc(&t, p);
        if (pid >= capacity || seen[pid]) abort();
        seen[pid] = 1;
        CHECK(p->public_pid == first + pid);
        CHECK(atomic_load(&t.entries[pid].proc) == p);
        if (i == 1) {
            CHECK(pid == 16);
            end_life(&t, p);
            p->pid = tv_pid_table_alloc(&t, p);
            CHECK(p->pid == pid);
            CHECK(p->public_pid == first + capacity + pid);
        }
    }
    tv_process* extra = fake_process();
    CHECK(tv_pid_table_alloc(&t, extra) == TV_PID_NONE);
    free(extra);
    for (uint32_t i = 0; i < capacity; ++i) {
        end_life(&t, procs[i]);
        free(procs[i]);
    }
    tv_pid_table_destroy(&t);
}

/* Keep slot 1 occupied while slot 0 runs out of numbers. The donor
 * must remain live and later skip the borrowed number on reuse. */
static void reversed_public_ids(void) {
    tv_pid_table table;
    tv_pid_table_init(&table, 2);
    tv_process* p = fake_process();
    tv_process* live = fake_process();
    /* Slot zero also owns the partial row in an odd-sized namespace. */
    uint64_t last = table.public_rows + table.public_tail - 1;
    atomic_store(&table.entries[0].guard_generation, last);
    atomic_store(&table.entries[0].alloc_gen, UINT32_MAX - 2);
    p->pid = tv_pid_table_alloc(&table, p);
    live->pid = tv_pid_table_alloc(&table, live);
    CHECK(p->public_pid == table.public_base + 2 * last);
    CHECK(live->public_pid == table.public_base + 1);
    uint64_t old = p->guard_generation;
    tv_guard_ended_set(old, table.guard_ended);
    end_life(&table, p);
    p->pid = tv_pid_table_alloc(&table, p);
    CHECK(p->pid == 0 && p->public_pid == table.public_base + 3);
    CHECK(p->guard_generation == old + 1);
    CHECK(!tv_guard_ended_get(p->guard_generation, table.guard_ended));
    CHECK(tv_guard_ended_get(old, table.guard_ended));
    CHECK(!tv_guard_ended_get(live->guard_generation, table.guard_ended + 1));
    CHECK(atomic_load(&table.entries[1].proc) == live);
    tv_guard_ended_set(live->guard_generation, table.guard_ended + 1);
    end_life(&table, live);
    live->pid = tv_pid_table_alloc(&table, live);
    CHECK(live->pid == 1 && live->public_pid == table.public_base + 5);
    CHECK(live->guard_generation == 3);
    end_life(&table, live);
    end_life(&table, p);
    free(live);
    free(p);
    tv_pid_table_destroy(&table);
}

/* Slot 0 starts its search at 1. Cross both byte boundaries, exhaust the
 * cached donor externally, and move on to the last available donor. */
static void donor_hint_rollover(void) {
    tv_pid_table table;
    tv_pid_table_init(&table, 65537);
    tv_process* p = fake_process();
    for (unsigned i = 0; i < table.capacity; ++i)
        atomic_store(&table.entries[i].guard_generation, table.public_rows + 1);
    atomic_store(&table.entries[255].guard_generation, 0);
    atomic_store(&table.entries[65535].guard_generation, 0);
    for (unsigned i = 0; i < 4; ++i) {
        if (i == 2) atomic_store(&table.entries[255].guard_generation, table.public_rows + 1);
        p->pid = tv_pid_table_alloc(&table, p);
        CHECK(p->pid == 0);
        uint32_t donor = i < 2 ? 255 : 65535;
        CHECK(p->public_pid == table.public_base + donor + (i % 2) * table.capacity);
        CHECK(table.entries[0].donor_hint[0] == (uint8_t)(donor + 1));
        CHECK(table.entries[0].donor_hint[1] == (i < 2));
        CHECK(table.entries[0].donor_hint[2] == (i >= 2));
        end_life(&table, p);
    }
    free(p);
    tv_pid_table_destroy(&table);
}

/* Three threads race through every remaining number, including a partial row. */
enum { tail_count = 170 };
typedef struct {
    tv_pid_table* table;
    tv_worker* worker;
    _Atomic unsigned* ready;
    uint64_t ids[tail_count];
} tail_race;

static void* consume_tail(void* arg) {
    tail_race* r = arg;
    tv_process* p = fake_process();
    atomic_fetch_add(r->ready, 1);
    while (atomic_load(r->ready) < 3) tv_thread_yield();
    for (unsigned i = 0; i < tail_count; ++i) {
        p->pid = tv_pid_table_alloc_w(r->table, p, r->worker);
        if (p->pid == TV_PID_NONE) abort();
        r->ids[i] = p->public_pid;
        end_life(r->table, p);
    }
    free(p);
    return NULL;
}

static void concurrent_tail(void) {
    tv_pid_table table;
    tv_pid_table_init(&table, 127);
    uint64_t start = TV_PUBLIC_PID_LIMIT - 3 * tail_count;
    table.public_base = start;
    table.public_rows = (TV_PUBLIC_PID_LIMIT - start) / table.capacity;
    table.public_tail = (TV_PUBLIC_PID_LIMIT - start) % table.capacity;
    tv_worker* w = calloc(3, sizeof *w);
    if (!w) abort();
    unsigned char seen[3 * tail_count] = {0};
    _Atomic unsigned ready = 0;
    tail_race races[3];
    tv_thread_t threads[3];
    for (unsigned i = 0; i < 3; i++) {
        races[i] = (tail_race){ &table, &w[i], &ready, {0} };
        if (tv_thread_create(&threads[i], consume_tail, &races[i], 0)) abort();
    }
    for (unsigned i = 0; i < 3; i++) {
        tv_thread_join(threads[i], NULL);
        for (unsigned j = 0; j < tail_count; ++j) {
            uint64_t id = races[i].ids[j];
            if (id < start || id >= TV_PUBLIC_PID_LIMIT) abort();
            CHECK(!seen[id - start]++);
        }
    }
    free(w);
    tv_pid_table_destroy(&table);
}

int main(void) {
    donor_hint_rollover();
    reversed_public_ids();
    concurrent_tail();
    fresh_and_recycled_slots();
    stale_pin_on_free_entry();
    spare_chain_reclaimed();
    spare_chain_being_moved();
#ifdef TV_CHAOS_HOOKS
    recycle_claim_given_back();
#endif
    concurrent_pins();
    inbox_reuse();
    tv_pid_table t;
    tv_pid_table_init(&t, 8);

    tv_process* a = fake_process();
    uint32_t pid = tv_pid_table_alloc(&t, a);
    CHECK(pid == 0);
    CHECK(a->pid_gen == 1);
    a->pid = pid;

    /* Push the entry to the edge of the counter as if it had lived 2^31 lives already. */
    atomic_store(&t.entries[pid].alloc_gen, UINT32_MAX - 1);
    a->pid_gen = UINT32_MAX - 1;
    uint32_t gen_a = a->pid_gen;
    CHECK(!tv_pid_recycled(&t, pid, gen_a));

    end_life(&t, a);
    CHECK(atomic_load(&t.entries[pid].alloc_gen) == UINT32_MAX);
    CHECK(tv_pid_recycled(&t, pid, gen_a));
    CHECK(atomic_load(&t.free_count) == 1);

    /* The next allocation reuses the pid and wraps the generation to zero. */
    tv_process* b = fake_process();
    uint32_t pid_b = tv_pid_table_alloc(&t, b);
    b->pid = pid_b;
    CHECK(pid_b == pid);
    CHECK(b->pid_gen == 0);
    CHECK(!tv_pid_recycled(&t, pid, b->pid_gen));
    CHECK(tv_pid_recycled(&t, pid, gen_a));
    CHECK(tv_pid_recycled(&t, pid, UINT32_MAX));
    CHECK(atomic_load(&t.entries[pid].proc) == b);

    /* A dead child crediting a parent whose generation moved on finds no parent. */
    tv_process* c = fake_process();
    c->pid = tv_pid_table_alloc(&t, c);
    CHECK(c->pid != pid);
    tv_pid_table_on_death(&t, c->pid, pid, gen_a, 0);
    CHECK(atomic_load(&t.entries[c->pid].redirect_to) == UINT32_MAX);
    CHECK(atomic_load(&t.entries[pid].chain_refcount) == 0);
    tv_pid_table_forget(&t, c);
    tv_pid_entry_maybe_recycle(&t, c->pid);

    /* The same credit against the live generation lands. */
    tv_process* d = fake_process();
    d->pid = tv_pid_table_alloc(&t, d);
    tv_pid_table_on_death(&t, d->pid, pid, b->pid_gen, 0);
    CHECK(atomic_load(&t.entries[d->pid].redirect_to) == UINT32_MAX);
    CHECK(atomic_load(&t.entries[pid].chain_refcount) == 0);
    tv_pid_table_forget(&t, d);

    /* Lives after the wrap count on from zero, once the last child's entry released its credit. */
    tv_pid_entry_maybe_recycle(&t, d->pid);
    CHECK(atomic_load(&t.entries[pid].chain_refcount) == 0);
    end_life(&t, b);
    CHECK(atomic_load(&t.entries[pid].alloc_gen) == 1);
    tv_process* e = fake_process();
    e->pid = tv_pid_table_alloc(&t, e);
    CHECK(e->pid == pid);
    CHECK(e->pid_gen == 2);
    CHECK(tv_pid_recycled(&t, pid, 0));
    CHECK(!tv_pid_recycled(&t, pid, 2));
    tv_pid_table_forget(&t, e);

    tv_pid_table_destroy(&t);
    free(a); free(b); free(c); free(d); free(e);
    printf("=== pid generation wrap: %d failed ===\n", failed);
    return failed != 0;
}
