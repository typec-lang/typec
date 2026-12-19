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
    atomic_store(&t->next_public_pid, TV_PUBLIC_PID_LIMIT - (1u << (bits - 1)) - 4);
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
    uint64_t next_public = atomic_load(&t->next_public_pid);
    for (int i = 0; i < 32; ++i)
        CHECK(tv_pid_table_alloc(t, refused) == TV_PID_NONE);
    CHECK(atomic_load(&t->next_pid) == t->capacity);
    CHECK(atomic_load(&t->next_public_pid) == next_public);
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
    CHECK(b->public_pid == TV_PUBLIC_PID_LIMIT - 1);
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

int main(void) {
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
    CHECK(atomic_load(&t.entries[d->pid].redirect_to) == pid);
    CHECK(atomic_load(&t.entries[pid].chain_refcount) == 1);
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
