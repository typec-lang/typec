
#include "../tv_packed_state.h"
#include "../tv_process.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdatomic.h>
#include "tv_thread.h"
#include "tv_malloc.h"

static int tests_run = 0;
static int tests_passed = 0;

#define TEST(name) \
    do { \
        tests_run++; \
        printf("  [%2d] %-50s ", tests_run, name); \
    } while (0)

#define PASS() \
    do { \
        tests_passed++; \
        printf("PASS\n"); \
    } while (0)

#define FAIL(msg) \
    do { \
        printf("FAIL: %s\n", msg); \
    } while (0)

#define ASSERT_EQ(a, b, msg) \
    do { \
        if ((a) != (b)) { \
            printf("FAIL: %s (got %llu, expected %llu)\n", msg, \
                   (unsigned long long)(a), (unsigned long long)(b)); \
            return; \
        } \
    } while (0)


static void test_basic_roundtrip(void) {
    TEST("basic pack/unpack round-trip");

    tv_packed_state_t ps = tv_ps_make(2, 0x03, 1, 42, 0xDEADBEEF);

    ASSERT_EQ(ps_state(ps),            2,          "state");
    ASSERT_EQ(ps_kill_flags(ps),       0x03,       "kill_flags");
    ASSERT_EQ(ps_destroy_claimed(ps),  1,          "destroy_claimed");
    ASSERT_EQ(ps_select_gen(ps),       42,         "select_gen");
    ASSERT_EQ(ps_token(ps),           0xDEADBEEF, "token");

    PASS();
}


static void test_zero_state(void) {
    TEST("zero state (all fields 0)");

    tv_packed_state_t ps = tv_ps_make(0, 0, 0, 0, 0);

    ASSERT_EQ(ps_state(ps),            0, "state");
    ASSERT_EQ(ps_kill_flags(ps),       0, "kill_flags");
    ASSERT_EQ(ps_destroy_claimed(ps),  0, "destroy_claimed");
    ASSERT_EQ(ps_select_gen(ps),       0, "select_gen");
    ASSERT_EQ(ps_token(ps),           0, "token");
    ASSERT_EQ(tv_u128_lo(ps) | tv_u128_hi(ps), 0, "raw value should be 0");

    PASS();
}


static void test_max_values(void) {
    TEST("max values for all fields");

    tv_packed_state_t ps = tv_ps_make(0xFF, 0xFF, 0xFF, 0xFFFFFFFF, UINTPTR_MAX);

    ASSERT_EQ(ps_state(ps),            0x7F,         "state");
    ASSERT_EQ(ps_early(ps),            1,            "early bit");
    ASSERT_EQ(ps_kill_flags(ps),       0xFF,         "kill_flags");
    ASSERT_EQ(ps_destroy_claimed(ps),  0xFF,         "destroy_claimed");
    ASSERT_EQ(ps_select_gen(ps),       0xFFFFFFFF,   "select_gen");
    ASSERT_EQ(ps_token(ps),           UINTPTR_MAX,  "token");
    ASSERT_EQ(tv_u128_lo(ps), 0xFFFFFFFF00FFFFFFULL, "bits 24-31 stay zero with every field full");

    PASS();
}


static void test_early_bit(void) {
    TEST("early bit reads through the state, clears on transition");

    tv_packed_state_t ps = tv_ps_make(1 | PS_STATE_EARLY, 0x02, 0, 0, 0);
    ASSERT_EQ(ps_state(ps),      1,    "state reads through the bit");
    ASSERT_EQ(ps_early(ps),      1,    "bit is set");
    ASSERT_EQ(ps_kill_flags(ps), 0x02, "bit does not bleed into kill_flags");

    tv_packed_state_t ps2 = ps_set_state(ps, 0);
    ASSERT_EQ(ps_state(ps2),      0,    "transition sets the state");
    ASSERT_EQ(ps_early(ps2),      0,    "transition clears the bit");
    ASSERT_EQ(ps_kill_flags(ps2), 0x02, "transition keeps kill_flags");

    PASS();
}


static void test_field_isolation(void) {
    TEST("field isolation — no bleed between fields");

    tv_packed_state_t ps1 = tv_ps_make(6, 0, 0, 0, 0);
    ASSERT_EQ(ps_state(ps1), 6, "state-only: state");
    ASSERT_EQ(ps_kill_flags(ps1), 0, "state-only: kill_flags");
    ASSERT_EQ(ps_destroy_claimed(ps1), 0, "state-only: destroy_claimed");
    ASSERT_EQ(ps_token(ps1), 0, "state-only: token");

    tv_packed_state_t ps2 = tv_ps_make(0, 0xFF, 0, 0, 0);
    ASSERT_EQ(ps_state(ps2), 0, "kill-only: state");
    ASSERT_EQ(ps_early(ps2), 0, "kill-only: early bit");
    ASSERT_EQ(ps_kill_flags(ps2), 0xFF, "kill-only: kill_flags");
    ASSERT_EQ(ps_destroy_claimed(ps2), 0, "kill-only: destroy_claimed");
    ASSERT_EQ(ps_select_gen(ps2), 0, "kill-only: select_gen");

    tv_packed_state_t ps3 = tv_ps_make(0, 0, 0, 0, 0x123456789ABCDEF0UL);
    ASSERT_EQ(ps_state(ps3), 0, "token-only: state");
    ASSERT_EQ(ps_kill_flags(ps3), 0, "token-only: kill_flags");
    ASSERT_EQ(ps_destroy_claimed(ps3), 0, "token-only: destroy_claimed");
    ASSERT_EQ(ps_select_gen(ps3), 0, "token-only: select_gen");
    ASSERT_EQ(ps_token(ps3), 0x123456789ABCDEF0UL, "token-only: token");

    tv_packed_state_t ps4 = tv_ps_make(0, 0, 0, 0xDEADBEEF, 0);
    ASSERT_EQ(ps_state(ps4), 0, "gen-only: state");
    ASSERT_EQ(ps_kill_flags(ps4), 0, "gen-only: kill_flags");
    ASSERT_EQ(ps_destroy_claimed(ps4), 0, "gen-only: destroy_claimed");
    ASSERT_EQ(ps_select_gen(ps4), 0xDEADBEEF, "gen-only: select_gen");
    ASSERT_EQ(ps_token(ps4), 0, "gen-only: token");

    tv_packed_state_t ps5 = tv_ps_make(0, 0, 0xFF, 0, 0);
    ASSERT_EQ(ps_destroy_claimed(ps5), 0xFF, "claim-only: destroy_claimed");
    ASSERT_EQ(ps_state(ps5), 0, "claim-only: state");
    ASSERT_EQ(ps_kill_flags(ps5), 0, "claim-only: kill_flags");
    ASSERT_EQ(ps_select_gen(ps5), 0, "claim-only: select_gen");
    ASSERT_EQ(ps_token(ps5), 0, "claim-only: token");

    PASS();
}


static void test_field_modification(void) {
    TEST("field modification preserves other fields");

    tv_packed_state_t ps = tv_ps_make(1, 0x02, 0, 100, 0xCAFE);

    tv_packed_state_t ps2 = ps_set_state(ps, 2);
    ASSERT_EQ(ps_state(ps2), 2, "new state");
    ASSERT_EQ(ps_kill_flags(ps2), 0x02, "kill_flags preserved");
    ASSERT_EQ(ps_destroy_claimed(ps2), 0, "destroy_claimed preserved");
    ASSERT_EQ(ps_select_gen(ps2), 100, "select_gen preserved");
    ASSERT_EQ(ps_token(ps2), 0xCAFE, "token preserved");

    tv_packed_state_t ps4 = ps_set_token(ps, 0xBEEF);
    ASSERT_EQ(ps_state(ps4), 1, "state preserved");
    ASSERT_EQ(ps_kill_flags(ps4), 0x02, "kill_flags preserved");
    ASSERT_EQ(ps_token(ps4), 0xBEEF, "new token");
    ASSERT_EQ(ps_select_gen(ps4), 100, "select_gen preserved");

    tv_packed_state_t ps5 = ps_or_kill_flags(ps, 0x01);
    ASSERT_EQ(ps_kill_flags(ps5), 0x03, "or'd kill_flags");
    ASSERT_EQ(ps_state(ps5), 1, "state preserved after or");

    tv_packed_state_t ps7 = ps_inc_select_gen(ps);
    ASSERT_EQ(ps_select_gen(ps7), 101, "incremented select_gen");
    ASSERT_EQ(ps_state(ps7), 1, "state preserved after inc_gen");

    tv_packed_state_t ps8 = ps_set_destroy_claimed(ps, 1);
    ASSERT_EQ(ps_destroy_claimed(ps8), 1, "set destroy_claimed");
    ASSERT_EQ(ps_state(ps8), 1, "state preserved");
    ASSERT_EQ(ps_kill_flags(ps8), 0x02, "kill_flags preserved");
    ASSERT_EQ(ps_select_gen(ps8), 100, "select_gen preserved");
    ASSERT_EQ(ps_token(ps8), 0xCAFE, "token preserved");

    tv_packed_state_t ps9 = ps_inc_select_gen(ps_or_kill_flags(ps_set_state(ps8, 2), 0x01));
    ASSERT_EQ(ps_destroy_claimed(ps9), 1, "destroy_claimed survives state, kill and gen changes");
    ASSERT_EQ(ps_state(ps9), 2, "state after the three changes");
    ASSERT_EQ(ps_kill_flags(ps9), 0x03, "kill_flags after the three changes");
    ASSERT_EQ(ps_select_gen(ps9), 101, "select_gen after the three changes");

    tv_packed_state_t full = tv_ps_make(1 | PS_STATE_EARLY, 0x02, 1, 100, 0xCAFE);
    tv_packed_state_t ops[3] = {
        ps_or_kill_flags(full, 0x01),
        ps_set_token(full, 0xBEEF),
        ps_inc_select_gen(full),
    };
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(ps_state(ops[i]), 1, "state survives an operation on another field");
        ASSERT_EQ(ps_early(ops[i]), 1, "the early bit survives an operation on another field");
        ASSERT_EQ(ps_destroy_claimed(ops[i]), 1, "destroy_claimed survives an operation on another field");
        ASSERT_EQ(ps_kill_flags(ops[i]), i == 0 ? 0x03 : 0x02, "kill_flags change only on their own operation");
        ASSERT_EQ(ps_select_gen(ops[i]), i == 2 ? 101 : 100, "select_gen changes only on its own operation");
        ASSERT_EQ(ps_token(ops[i]), i == 1 ? 0xBEEF : 0xCAFE, "token changes only on its own operation");
    }
    tv_packed_state_t claimed = ps_set_destroy_claimed(full, 0);
    ASSERT_EQ(ps_early(claimed), 1, "the early bit survives a destroy_claimed change");
    ASSERT_EQ(tv_u128_lo(claimed) >> 24 & 0xFF, 0, "bits 24-31 stay zero after a destroy_claimed change");

    PASS();
}


static void test_lifecycle_transitions(void) {
    TEST("realistic process lifecycle transitions");

    tv_packed_state_t ps = tv_ps_make(0, 0, 0, 0, 0);
    ASSERT_EQ(ps_state(ps), 0, "initial: READY");

    ps = ps_set_state(ps, 1);
    ASSERT_EQ(ps_state(ps), 1, "dispatched: RUNNING");

    uintptr_t fake_token = 0x12345678ABCD0000UL;
    ps = ps_set_token(ps, fake_token);
    ps = ps_inc_select_gen(ps);
    ps = ps_set_state(ps, 2);
    ASSERT_EQ(ps_state(ps), 2, "blocking: WAITING_CHAN");
    ASSERT_EQ(ps_token(ps), fake_token, "blocking: token set");
    ASSERT_EQ(ps_select_gen(ps), 1, "blocking: gen incremented");

    ps = ps_set_state(ps, 0);
    ps = ps_set_token(ps, 0);
    ASSERT_EQ(ps_state(ps), 0, "woken: READY");
    ASSERT_EQ(ps_token(ps), 0, "woken: token cleared");
    ASSERT_EQ(ps_select_gen(ps), 1, "woken: gen preserved");

    ps = ps_or_kill_flags(ps, 0x01);
    ASSERT_EQ(ps_kill_flags(ps), 0x01, "killed: FATAL set");
    ASSERT_EQ(ps_state(ps), 0, "killed: state preserved");

    ps = ps_set_state(ps, 6);
    ASSERT_EQ(ps_state(ps), 6, "complete: DEAD");

    ps = ps_set_destroy_claimed(ps, 1);
    ASSERT_EQ(ps_destroy_claimed(ps), 1, "destroy: claimed");
    ASSERT_EQ(ps_state(ps), 6, "destroy: still DEAD");

    PASS();
}


static void test_atomic_cas(void) {
    TEST("atomic CAS helpers");

    atomic_packed_state_t target;
    tv_packed_state_t init = tv_ps_make(1, 0, 0, 0, 0);
    tv_ps_store(&target, init);

    tv_packed_state_t loaded = tv_ps_load(&target);
    ASSERT_EQ(ps_state(loaded), 1, "load: state");

    tv_packed_state_t expected = init;
    tv_packed_state_t desired = ps_set_state(init, 2);
    bool ok = tv_ps_cas(&target, &expected, desired);
    ASSERT_EQ(ok, true, "CAS success");
    ASSERT_EQ(ps_state(tv_ps_load(&target)), 2, "CAS result");

    expected = init;
    desired = ps_set_state(init, 3);
    ok = tv_ps_cas(&target, &expected, desired);
    ASSERT_EQ(ok, false, "CAS failure");
    ASSERT_EQ(ps_state(expected), 2, "CAS failure updates expected");

    PASS();
}


static void test_atomic_kill_flags(void) {
    TEST("atomic CAS-loop kill_flags helpers");

    atomic_packed_state_t target;
    tv_packed_state_t init = tv_ps_make(1, 0, 1, 42, 0xBEEF);
    tv_ps_store(&target, init);

    tv_packed_state_t old = tv_ps_or_kill_flags(&target, 0x01);
    ASSERT_EQ(ps_kill_flags(old), 0, "or: old kill_flags was 0");
    tv_packed_state_t cur = tv_ps_load(&target);
    ASSERT_EQ(ps_kill_flags(cur), 0x01, "or: new kill_flags has FATAL");
    ASSERT_EQ(ps_state(cur), 1, "or: state preserved");
    ASSERT_EQ(ps_destroy_claimed(cur), 1, "or: destroy_claimed preserved");
    ASSERT_EQ(ps_select_gen(cur), 42, "or: select_gen preserved");
    ASSERT_EQ(ps_token(cur), 0xBEEF, "or: token preserved");

    old = tv_ps_or_kill_flags(&target, 0x02);
    ASSERT_EQ(ps_kill_flags(old), 0x01, "or: the second call returns the word before it");
    cur = tv_ps_load(&target);
    ASSERT_EQ(ps_kill_flags(cur), 0x03, "or: both flags set");
    ASSERT_EQ(ps_state(cur), 1, "or: state preserved after the second flag");
    ASSERT_EQ(ps_destroy_claimed(cur), 1, "or: destroy_claimed preserved after the second flag");
    ASSERT_EQ(ps_select_gen(cur), 42, "or: select_gen preserved after the second flag");
    ASSERT_EQ(ps_token(cur), 0xBEEF, "or: token preserved after the second flag");

    old = tv_ps_or_kill_flags(&target, 0x02);
    ASSERT_EQ(ps_kill_flags(old), 0x03, "or: a flag already set returns the word unchanged");
    ASSERT_EQ(ps_kill_flags(tv_ps_load(&target)), 0x03, "or: setting a set flag changes nothing");

    PASS();
}


#define CONTENTION_ITERS 100000

static atomic_packed_state_t contention_target;

static void* contention_worker(void* arg) {
    int thread_id = *(int*)arg;
    (void)thread_id;

    for (int i = 0; i < CONTENTION_ITERS; i++) {
        tv_packed_state_t old = tv_ps_load(&contention_target);
        tv_packed_state_t desired;
        do {
            desired = ps_inc_select_gen(old);
        } while (!tv_ps_cas_weak(&contention_target, &old, desired));
    }
    return NULL;
}

static void test_concurrent_cas(void) {
    TEST("concurrent 128-bit CAS (4 threads x 100k ops)");

    tv_packed_state_t init = tv_ps_make(1, 0x02, 1, 0, 0xCAFEBABE);
    tv_ps_store(&contention_target, init);

    int ids[4] = {0, 1, 2, 3};
    tv_thread_t threads[4];
    for (int i = 0; i < 4; i++)
        tv_thread_create(&threads[i], contention_worker, &ids[i], 0);
    for (int i = 0; i < 4; i++)
        tv_thread_join(threads[i], NULL);

    tv_packed_state_t final_ps = tv_ps_load(&contention_target);

    uint32_t expected_gen = 4 * CONTENTION_ITERS;
    ASSERT_EQ(ps_select_gen(final_ps), expected_gen, "gen == 4 * iters");

    ASSERT_EQ(ps_state(final_ps), 1, "state preserved under contention");
    ASSERT_EQ(ps_kill_flags(final_ps), 0x02, "kill_flags preserved");
    ASSERT_EQ(ps_destroy_claimed(final_ps), 1, "destroy_claimed preserved");
    ASSERT_EQ(ps_token(final_ps), 0xCAFEBABE, "token preserved under contention");

    PASS();
}


#define TEAR_ITERS 2000000
#define TEAR_READERS 3

#if defined(_MSC_VER) && !defined(__clang__)
#define TEAR_NOINLINE __declspec(noinline)
#else
#define TEAR_NOINLINE __attribute__((noinline))
#endif

static atomic_packed_state_t* tear_target;
static _Atomic int tear_stop;

TEAR_NOINLINE static void tear_store(atomic_packed_state_t* t, uint64_t lo, uint64_t hi) {
    tv_ps_store(t, tv_u128_make(lo, hi));
}

TEAR_NOINLINE static void tear_swap(atomic_packed_state_t* t, uint64_t lo, uint64_t hi) {
    tv_packed_state_t old = tv_ps_load(t);
    while (!tv_ps_cas_weak(t, &old, tv_u128_make(lo, hi))) { }
}

TEAR_NOINLINE static int tear_is_whole(atomic_packed_state_t* t, uint64_t a, uint64_t b) {
    tv_packed_state_t v = tv_ps_load(t);
    return (tv_u128_lo(v) == a && tv_u128_hi(v) == b)
        || (tv_u128_lo(v) == b && tv_u128_hi(v) == a);
}

static void* tear_writer_store(void* arg) {
    uint64_t* pat = (uint64_t*)arg;
    for (long i = 0; i < TEAR_ITERS; i++) tear_store(tear_target, pat[i & 1], pat[(i & 1) ^ 1]);
    atomic_store(&tear_stop, 1);
    return NULL;
}

static void* tear_writer_cas(void* arg) {
    uint64_t* pat = (uint64_t*)arg;
    for (long i = 0; i < TEAR_ITERS; i++) tear_swap(tear_target, pat[i & 1], pat[(i & 1) ^ 1]);
    atomic_store(&tear_stop, 1);
    return NULL;
}

typedef struct { long loads, torn; } tear_count;

static uint64_t tear_pat[2];

static void* tear_reader(void* arg) {
    tear_count* c = (tear_count*)arg;
    while (!atomic_load(&tear_stop)) {
        c->loads++;
        if (!tear_is_whole(tear_target, tear_pat[0], tear_pat[1])) c->torn++;
    }
    return NULL;
}

static void run_tear(const char* name, tv_thread_fn writer) {
    TEST(name);
    tear_pat[0] = 0;
    tear_pat[1] = ~(uint64_t)0;
    if (!tear_target) tear_target = (atomic_packed_state_t*)TV_ALIGNED_ALLOC(16, sizeof *tear_target);
    tv_ps_store(tear_target, tv_u128_make(tear_pat[0], tear_pat[1]));
    atomic_store(&tear_stop, 0);
    tear_count counts[TEAR_READERS];
    memset(counts, 0, sizeof counts);
    tv_thread_t readers[TEAR_READERS];
    tv_thread_t w;
    for (int i = 0; i < TEAR_READERS; i++)
        tv_thread_create(&readers[i], tear_reader, &counts[i], 0);
    tv_thread_create(&w, writer, tear_pat, 0);
    tv_thread_join(w, NULL);
    long loads = 0, torn = 0;
    for (int i = 0; i < TEAR_READERS; i++) {
        tv_thread_join(readers[i], NULL);
        loads += counts[i].loads;
        torn += counts[i].torn;
    }
    if (loads < 1000) {
        printf("FAIL: readers ran only %ld loads beside the writer\n", loads);
        return;
    }
    if (torn != 0) {
        printf("FAIL: %ld of %ld loads saw a torn 128-bit value\n", torn, loads);
        return;
    }
    PASS();
}

static void test_torn_store(void) {
    run_tear("no torn value between a 128-bit store and loads", tear_writer_store);
}

static void test_torn_cas(void) {
    run_tear("no torn value between a 128-bit CAS and loads", tear_writer_cas);
}


static void test_select_gen_overflow(void) {
    TEST("select_gen overflow wraps to 0");

    tv_packed_state_t ps = tv_ps_make(1, 0, 0, 0xFFFFFFFF, 0);
    ps = ps_inc_select_gen(ps);
    ASSERT_EQ(ps_select_gen(ps), 0, "gen wrapped to 0");
    ASSERT_EQ(ps_state(ps), 1, "state preserved after gen overflow");

    PASS();
}


static void test_real_pointer(void) {
    TEST("real pointer round-trip");

    int dummy;
    uintptr_t real_ptr = (uintptr_t)&dummy;

    tv_packed_state_t ps = tv_ps_make(2, 0x01, 1, 999, real_ptr);
    ASSERT_EQ(ps_token(ps), real_ptr, "real pointer round-trips");

    ps = ps_set_state(ps, 0);
    ASSERT_EQ(ps_token(ps), real_ptr, "pointer survives state change");

    ps = ps_inc_select_gen(ps);
    ASSERT_EQ(ps_token(ps), real_ptr, "pointer survives gen change");

    PASS();
}


static void test_dekker_pattern(void) {
    TEST("Dekker pattern: state + kill_flags atomically visible");

    atomic_packed_state_t target;
    tv_packed_state_t init = tv_ps_make(1, 0, 0, 0, 0);
    tv_ps_store(&target, init);

    tv_packed_state_t old = tv_ps_load(&target);
    tv_packed_state_t desired = ps_set_state(old, 2);
    desired = ps_set_token(desired, 0xAAAA);
    tv_ps_cas(&target, &old, desired);

    tv_packed_state_t snapshot = tv_ps_load(&target);
    ASSERT_EQ(ps_state(snapshot), 2, "killer sees WAITING_CHAN");
    ASSERT_EQ(ps_token(snapshot), 0xAAAA, "killer sees token");

    old = snapshot;
    desired = ps_set_state(old, 0);
    desired = ps_or_kill_flags(desired, 0x01);
    desired = ps_set_token(desired, 0);
    bool ok = tv_ps_cas(&target, &old, desired);
    ASSERT_EQ(ok, true, "killer CAS succeeds");

    tv_packed_state_t final_ps = tv_ps_load(&target);
    ASSERT_EQ(ps_state(final_ps), 0, "final: READY");
    ASSERT_EQ(ps_kill_flags(final_ps), 0x01, "final: FATAL set");
    ASSERT_EQ(ps_token(final_ps), 0, "final: token cleared");

    PASS();
}


static void test_transitions(void) {
    TEST("transition functions");
    atomic_packed_state_t w;
    tv_ps_store(&w, tv_ps_make(TV_PROC_RUNNING, 0, 0, 0, 0));
    ASSERT_EQ(tv_ps_wake(&w, TV_PROC_WAITING_CHAN), false, "wake on RUNNING loses");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_RUNNING, "state untouched after a lost wake");
    tv_ps_store(&w, tv_ps_make(TV_PROC_WAITING_CHAN, 0, 0, 0, 0));
    ASSERT_EQ(tv_ps_wake(&w, TV_PROC_WAITING_CHAN), true, "wake on WAITING_CHAN wins");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_READY, "a won wake lands on READY");

    tv_ps_store(&w, tv_ps_make(TV_PROC_WAITING_JOIN, 0, 0, 0, 0x41));
    ASSERT_EQ(tv_ps_join_wake(&w, 0x42), false, "join wake with the wrong token loses");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0x41, "token kept after a refused join wake");
    ASSERT_EQ(tv_ps_join_wake(&w, 0x41), true, "join wake with the right token wins");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0, "a won join wake clears the token");

    uint8_t seen = 0;
    tv_ps_store(&w, tv_ps_make(TV_PROC_WAITING_CHAN, 0, 0, 7, 0x51));
    ASSERT_EQ(tv_ps_claim_select(&w, 6, 0x51, &seen), TV_PS_SELECT_STALE_GEN, "stale generation");
    ASSERT_EQ(tv_ps_claim_select(&w, 7, 0x50, &seen), TV_PS_SELECT_STALE_TOKEN, "stale token");
    ASSERT_EQ(tv_ps_claim_select(&w, 7, 0x51, &seen), TV_PS_SELECT_WON, "claim wins");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_READY, "a won select claim lands on READY");
    ASSERT_EQ(tv_ps_claim_select(&w, 7, 0x51, &seen), TV_PS_SELECT_NOT_WAITING_SELF, "ready with own token");
    ASSERT_EQ(seen, TV_PROC_READY, "state_seen reports READY");
    ASSERT_EQ(tv_ps_recover_select(&w, 7, 0x51), false, "peer already owns the wake");
    tv_ps_store(&w, tv_ps_make(TV_PROC_WAITING_CHAN, 0, 0, 8, 0x52));
    ASSERT_EQ(tv_ps_recover_select(&w, 7, 0x52), false, "old generation cannot recover");
    ASSERT_EQ(tv_ps_recover_select(&w, 8, 0x51), false, "wrong token cannot recover");
    ASSERT_EQ(tv_ps_recover_select(&w, 8, 0x52), true, "matching attempt recovers");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_RUNNING, "recovery returns to running");
    ASSERT_EQ(tv_ps_recover_select(&w, 8, 0x52), false, "only one recovery");
    tv_ps_store(&w, tv_ps_make(TV_PROC_WAITING_IO, 0, 0, 7, 0x51));
    ASSERT_EQ(tv_ps_claim_select(&w, 7, 0x51, &seen), TV_PS_SELECT_NOT_WAITING, "another waiting state");

    tv_ps_store(&w, tv_ps_make(TV_PROC_DEAD, 0, 0, 0, 0));
    ASSERT_EQ(tv_ps_claim_destroy(&w), true, "the first destroy claim wins");
    ASSERT_EQ(tv_ps_claim_destroy(&w), false, "the second destroy claim is contested");

    tv_ps_store(&w, tv_ps_make(TV_PROC_WAITING_FD, 0, 0, 0, 0));
    ASSERT_EQ(tv_ps_recover_if_killed(&w, TV_PROC_WAITING_FD, false, NULL), false, "no flag, no recovery");
    tv_ps_or_kill_flags(&w, TV_KILL_FATAL);
    ASSERT_EQ(tv_ps_recover_if_killed(&w, TV_PROC_WAITING_FD, false, NULL), true, "the fatal flag recovers");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_READY, "recovery lands on READY");

    tv_ps_store(&w, tv_ps_make(TV_PROC_RUNNING, 0, 0, 0, 0));
    ASSERT_EQ(tv_ps_deliver_or_mark_early(&w, 9), TV_PS_MARKED_EARLY, "a running process gets the early bit");
    ASSERT_EQ(tv_ps_deliver_or_mark_early(&w, 9), TV_PS_NOT_DELIVERED, "the early bit is set once");
    ASSERT_EQ(tv_ps_park_fd_unless_early(&w, 9), TV_PS_TOOK_EARLY, "the early bit refuses the park");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_READY, "a refused park lands on READY");
    tv_ps_store(&w, tv_ps_make(TV_PROC_WAITING_FD, 0, 0, 0, 9));
    ASSERT_EQ(tv_ps_deliver_or_mark_early(&w, 8), TV_PS_NOT_DELIVERED, "a stale generation is not delivered");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_WAITING_FD, "the process stays parked");
    ASSERT_EQ(tv_ps_deliver_or_mark_early(&w, 9), TV_PS_DELIVERED, "a parked process is delivered");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0, "a delivery clears the token");
    PASS();
}

static void test_fd_wake_compares_generation(void) {
    TEST("the descriptor wake compares the generation inside the CAS");
    atomic_packed_state_t w;
    tv_ps_store(&w, tv_ps_make(TV_PROC_RUNNING, 0, 0, 0, 0));
    ASSERT_EQ(tv_ps_park_on(&w, TV_PROC_WAITING_FD, 0x1234, true), true, "the park stores the generation");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0x1234, "token holds the generation");
    ASSERT_EQ(tv_ps_wake_on(&w, TV_PROC_WAITING_FD, 0x1233), false, "an older generation loses");
    ASSERT_EQ(tv_ps_wake_on(&w, TV_PROC_WAITING_FD, 0x1235), false, "a newer generation loses too");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_WAITING_FD, "a lost wake leaves the process parked");
    ASSERT_EQ(tv_ps_wake_on(&w, TV_PROC_WAITING_CHAN, 0x1234), false, "the right generation in the wrong state loses");
    ASSERT_EQ(tv_ps_wake_on(&w, TV_PROC_WAITING_FD, 0x1234), true, "the matching generation wins");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_READY, "a won wake lands on READY");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0, "a won wake clears the token");
    ASSERT_EQ(tv_ps_wake_on(&w, TV_PROC_WAITING_FD, 0x1234), false, "the second completion for the same generation loses");

    tv_ps_store(&w, tv_ps_make(TV_PROC_RUNNING, 0, 0, 0, 0));
    ASSERT_EQ(tv_ps_park_fd_unless_early(&w, 0x77), TV_PS_PARKED, "the completion-port park lands");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0x77, "the completion-port park stores the generation");
    PASS();
}

static void test_park_refuses_killed(void) {
    TEST("the park refuses a fatally killed process");
    atomic_packed_state_t w;
    tv_ps_store(&w, tv_ps_make(TV_PROC_RUNNING, 0, 0, 3, 0x77));
    ASSERT_EQ(tv_ps_park(&w, TV_PROC_WAITING_FD), true, "no flag: the park lands");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_WAITING_FD, "parked on WAITING_FD");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0x77, "tv_ps_park leaves the token alone");
    tv_ps_unpark_self(&w, TV_PROC_RUNNING);
    ASSERT_EQ(tv_ps_park_on(&w, TV_PROC_WAITING_JOIN, 0x99, true), true, "no flag: the park with a token lands");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_WAITING_JOIN, "parked on WAITING_JOIN");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0x99, "tv_ps_park_on writes the token");
    tv_ps_unpark_self(&w, TV_PROC_RUNNING);

    tv_ps_or_kill_flags(&w, TV_KILL_FATAL);
    ASSERT_EQ(tv_ps_park(&w, TV_PROC_WAITING_CHAN), false, "FATAL set: the park refuses");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_RUNNING, "a refused park leaves RUNNING");
    ASSERT_EQ(tv_ps_park_on(&w, TV_PROC_WAITING_JOIN, 0x55, true), false, "FATAL set: the park with a token refuses");
    ASSERT_EQ(ps_token(tv_ps_load(&w)), 0x99, "a refused park leaves the token alone");
    ASSERT_EQ(tv_ps_park_fd_unless_early(&w, 5), TV_PS_KILLED, "FATAL set: the completion-port park refuses");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_RUNNING, "still RUNNING after the refused fd park");
    ASSERT_EQ(tv_ps_deliver_or_mark_early(&w, 5), TV_PS_MARKED_EARLY, "the early bit still lands on a killed process");
    ASSERT_EQ(tv_ps_park_fd_unless_early(&w, 5), TV_PS_TOOK_EARLY, "the early result wins over the kill");
    ASSERT_EQ(ps_state(tv_ps_load(&w)), TV_PROC_READY, "an early result lands on READY");
    PASS();
}

static atomic_packed_state_t park_race_target;

static void* park_race_killer(void* arg) {
    (void)arg;
    for (volatile int spin = 0; spin < 20000; spin++) { }
    tv_ps_or_kill_flags(&park_race_target, TV_KILL_FATAL);
    return NULL;
}

static void test_park_race_with_kill(void) {
    TEST("a park never lands once the kill flag is set (racing killer)");
    tv_ps_store(&park_race_target, tv_ps_make(TV_PROC_RUNNING, 0, 0, 0, 0));
    tv_thread_t killer;
    tv_thread_create(&killer, park_race_killer, NULL, 0);
    int landed = 0, refused = 0;
    for (long i = 0; i < 50000000L; i++) {
        if (tv_ps_park(&park_race_target, TV_PROC_WAITING_IO)) {
            landed++;
            tv_ps_unpark_self(&park_race_target, TV_PROC_RUNNING);
        } else {
            refused = 1;
            break;
        }
    }
    tv_thread_join(killer, NULL);
    ASSERT_EQ(refused, 1, "the park refused after the killer's flag");
    tv_packed_state_t final_ps = tv_ps_load(&park_race_target);
    ASSERT_EQ(ps_kill_flags(final_ps), TV_KILL_FATAL, "FATAL is set at the end");
    ASSERT_EQ(ps_state(final_ps), TV_PROC_RUNNING, "the process is RUNNING, not parked");
    ASSERT_EQ(tv_ps_park(&park_race_target, TV_PROC_WAITING_IO), false, "every later park refuses too");
    (void)landed;
    PASS();
}

int main(void) {
    printf("=== Packed State Unit Tests ===\n\n");

    test_basic_roundtrip();
    test_zero_state();
    test_max_values();
    test_early_bit();
    test_field_isolation();
    test_field_modification();
    test_lifecycle_transitions();
    test_atomic_cas();
    test_atomic_kill_flags();
    test_transitions();
    test_park_refuses_killed();
    test_park_race_with_kill();
    test_fd_wake_compares_generation();
    test_concurrent_cas();
    test_torn_store();
    test_torn_cas();
    test_select_gen_overflow();
    test_real_pointer();
    test_dekker_pattern();

    printf("\n%d/%d tests passed.\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
