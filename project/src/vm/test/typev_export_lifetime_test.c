#include "tv_export.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>

#define THREADS 4
#define PER_THREAD 8192
static tv_export_control* control;
static tv_export_release_item items[THREADS][PER_THREAD];
static _Atomic int start_producers = 1;

static void* producer(void* arg) {
    size_t id = (size_t)arg;
    while (!atomic_load_explicit(&start_producers, memory_order_acquire))
        tv_thread_yield();
    for (uint32_t i = 0; i < PER_THREAD; i += 63) {
        uint32_t count = PER_THREAD - i;
        if (count > 63) count = 63;
        tv_export_release_batch_control(control, &items[id][i], count);
    }
    tv_export_control_release(control);
    return NULL;
}

static void move_and_generation(void) {
    tv_export_table source, adopted;
    tv_export_table_init(&source);
    uint32_t handle = tv_export_alloc(&source, (void*)0x1000);
    uint32_t generation;
    tv_export_control* lease = tv_export_capture_lease(&source, handle, &generation);
    assert(lease && generation);
    tv_export_release_item rest[TV_EXPORT_GROUP_SIZE - 2];
    for (uint32_t i = 0; i < TV_EXPORT_GROUP_SIZE - 2; i++) {
        uint32_t h = tv_export_alloc(&source, (void*)(uintptr_t)(0x1100 + i));
        rest[i] = (tv_export_release_item){h, tv_export_handle_generation(&source, h)};
    }
    tv_export_table_move_from(&adopted, &source);
    assert(atomic_load(&lease->current_table) == &adopted);
    tv_export_release_batch_control(lease, rest, TV_EXPORT_GROUP_SIZE - 2);
    tv_export_release_control(lease, handle, generation);
    assert(tv_export_live_count(&adopted) == 0);
    assert(tv_export_table_is_empty(&adopted));
    uint32_t reused = tv_export_alloc(&adopted, (void*)0x2000);
    assert(reused == handle);
    uint32_t next = tv_export_handle_generation(&adopted, reused);
    assert(next != generation);
    tv_export_release_control(lease, handle, generation);
    assert(tv_export_live_count(&adopted) == 1);
    tv_export_release_control(lease, reused, next);
    assert(tv_export_table_is_empty(&adopted));
    tv_export_table_destroy(&adopted);
    assert(atomic_load(&lease->current_table) == NULL);
    tv_export_release_control(lease, handle, next);
    tv_export_control_release(lease);
    tv_export_table_destroy(&source);
    assert(tv_export_handle_generation(&source, handle) == 0);
    assert(!tv_export_capture_lease(&source, handle, NULL));
    tv_export_mark_roots(&source, NULL, NULL);
}

static void concurrent_batches(void) {
    tv_export_table table;
    tv_export_table_init(&table);
    control = table.control;
    for (size_t t = 0; t < THREADS; t++) {
        for (uint32_t i = 0; i < PER_THREAD; i++) {
            uint32_t handle = tv_export_alloc(&table, (void*)(uintptr_t)(0x1000 + i));
            items[t][i] = (tv_export_release_item){handle,
                tv_export_handle_generation(&table, handle)};
        }
    }
    tv_thread_t threads[THREADS];
    for (size_t t = 0; t < THREADS; t++) {
        tv_export_control_acquire(&table);
        assert(!tv_thread_create(&threads[t], producer, (void*)t, 0));
    }
    for (size_t t = 0; t < THREADS; t++) tv_thread_join(threads[t], NULL);
    assert(tv_export_table_is_empty(&table));
    assert(atomic_load(&control->refcount) == 1);
    for (uint32_t i = 0; i < 7; i++) tv_export_control_acquire(&table);
    tv_export_control_release_many(control, 7);
    assert(atomic_load(&control->refcount) == 1);
    tv_export_table_destroy(&table);
}

static void generation_exhaustion(void) {
    tv_export_table table;
    tv_export_table_init(&table);
    uint32_t h = tv_export_alloc(&table, (void*)0x1000);
    tv_export_collection* col = tv_export_dir_col(tv_export_dir_get(&table), 0);
    uint32_t group = tv_export_handle_slot(h) / TV_EXPORT_GROUP_SIZE;
    uint64_t state = atomic_load(&col->states[group]);
    atomic_store(&col->states[group], ((uint64_t)UINT32_MAX << 32) | (uint32_t)state);
    tv_export_release(&table, h, UINT32_MAX);
    assert(tv_export_table_is_empty(&table));
    assert(tv_export_alloc(&table, (void*)0x2000) != h);
    tv_export_table_destroy(&table);
}

static void concurrent_move_releases(void) {
    tv_export_table source, adopted, final;
    tv_export_table_init(&source);
    control = source.control;
    for (size_t t = 0; t < THREADS; t++) {
        for (uint32_t i = 0; i < PER_THREAD; i++) {
            uint32_t h = tv_export_alloc(&source, (void*)(uintptr_t)(0x1000 + i));
            items[t][i] = (tv_export_release_item){h,
                tv_export_handle_generation(&source, h)};
        }
    }
    atomic_store(&start_producers, 0);
    tv_thread_t threads[THREADS];
    for (size_t t = 0; t < THREADS; t++) {
        tv_export_control_acquire(&source);
        assert(!tv_thread_create(&threads[t], producer, (void*)t, 0));
    }
    atomic_store_explicit(&start_producers, 1, memory_order_release);
    tv_export_table_move_from(&adopted, &source);
    tv_export_table_move_from(&final, &adopted);
    tv_export_table_destroy(&source);
    tv_export_table_destroy(&adopted);
    for (size_t t = 0; t < THREADS; t++) tv_thread_join(threads[t], NULL);
    assert(tv_export_table_is_empty(&final));
    assert(atomic_load(&control->refcount) == 1);
    tv_export_table_destroy(&final);
}

static void owner_credits(void) {
    tv_export_table source, adopted;
    tv_export_table_init(&source);
    tv_export_release_item entries[129];
    tv_export_control* held[129];
    for (uint32_t i = 0; i < 129; i++) {
        entries[i].handle = tv_export_alloc(&source, (void*)(uintptr_t)(0x1000 + i));
        held[i] = tv_export_capture_owner_lease(&source, entries[i].handle, &entries[i].generation);
        assert(held[i] && entries[i].generation);
    }
    tv_export_control* c = source.control;
    assert(source.lease_credits == 63);
    assert(atomic_load(&c->refcount) == 193);
    tv_export_table_move_from(&adopted, &source);
    assert(adopted.lease_credits == 63 && source.lease_credits == 0);
    tv_export_release_batch_control(c, entries, 129);
    assert(tv_export_table_is_empty(&adopted));
    tv_export_table_destroy(&adopted);
    assert(atomic_load(&c->refcount) == 129);
    tv_export_release_batch_control(c, entries, 129);
    tv_export_control_release_many(c, 129);
    tv_export_table_destroy(&source);
}

#define REUSE_ROUNDS 1024
typedef struct release_lane {
    _Atomic int ready;
    tv_export_control* lease;
    tv_export_release_item entries[TV_EXPORT_GROUP_SIZE];
    uintptr_t values[TV_EXPORT_GROUP_SIZE];
} release_lane;

static void count_root(void* context, void* ptr) {
    assert((uintptr_t)ptr >= 0x1000);
    (*(uint32_t*)context)++;
}

static void* reuse_receiver(void* context) {
    release_lane* lane = context;
    tv_export_release_item stale[TV_EXPORT_GROUP_SIZE];
    int have_stale = 0;
    for (uint32_t round = 0; round < REUSE_ROUNDS; round++) {
        while (!atomic_load_explicit(&lane->ready, memory_order_acquire))
            tv_thread_yield();
        tv_export_control* lease = lane->lease;
        if (have_stale)
            tv_export_release_batch_control(lease, stale, TV_EXPORT_GROUP_SIZE);
        tv_export_dir* dir = atomic_load_explicit(&lease->dir, memory_order_acquire);
        for (uint32_t i = 0; i < TV_EXPORT_GROUP_SIZE; i++) {
            uint32_t h = lane->entries[i].handle;
            uint32_t slot = tv_export_handle_slot(h);
            tv_export_collection* col = tv_export_dir_col(dir, tv_export_handle_col(h));
            uint64_t state = atomic_load_explicit(&col->states[slot / TV_EXPORT_GROUP_SIZE], memory_order_acquire);
            assert((uint32_t)(state >> 32) == lane->entries[i].generation);
            assert((uint32_t)state & (UINT32_C(1) << (slot % TV_EXPORT_GROUP_SIZE)));
            assert((uintptr_t)col->ptrs[slot] == lane->values[i]);
            stale[i] = lane->entries[i];
        }
        have_stale = 1;
        tv_export_release_batch_control(lease, lane->entries, TV_EXPORT_GROUP_SIZE);
        tv_export_control_release_many(lease, TV_EXPORT_GROUP_SIZE);
        atomic_store_explicit(&lane->ready, 0, memory_order_release);
    }
    return NULL;
}

static void concurrent_owner_reuse(void) {
    tv_export_table table;
    tv_export_table_init(&table);
    release_lane lanes[THREADS] = {0};
    tv_thread_t receivers[THREADS];
    for (uint32_t i = 0; i < THREADS; i++) {
        atomic_init(&lanes[i].ready, 0);
        assert(!tv_thread_create(&receivers[i], reuse_receiver, &lanes[i], 0));
    }
    for (uint32_t round = 0; round < REUSE_ROUNDS; round++) {
        for (uint32_t i = 0; i < THREADS; i++) {
            release_lane* lane = &lanes[i];
            while (atomic_load_explicit(&lane->ready, memory_order_acquire))
                tv_thread_yield();
            for (uint32_t j = 0; j < TV_EXPORT_GROUP_SIZE; j++) {
                uintptr_t value = 0x1000 + ((round * THREADS + i) * TV_EXPORT_GROUP_SIZE + j) * 16;
                uint32_t h = tv_export_alloc(&table, (void*)value);
                lane->entries[j].handle = h;
                lane->values[j] = value;
                lane->lease = tv_export_capture_owner_lease(&table, h, &lane->entries[j].generation);
                assert(lane->lease);
            }
            atomic_store_explicit(&lane->ready, 1, memory_order_release);
        }
        uint32_t roots = 0;
        tv_export_mark_roots(&table, count_root, &roots);
    }
    for (uint32_t i = 0; i < THREADS; i++) tv_thread_join(receivers[i], NULL);
    assert(tv_export_table_is_empty(&table));
    assert(atomic_load(&table.control->refcount) == table.lease_credits + 1);
    assert(tv_export_dir_count(tv_export_dir_get(&table)) <= 2);
    tv_export_table_destroy(&table);
}

static void sparse_group_roots(void) {
    enum { HELD = TV_EXPORT_GROUPS * 4 };
    tv_export_table table;
    tv_export_table_init(&table);
    tv_export_release_item held[HELD];
    for (uint32_t i = 0; i < HELD; i++) {
        uint32_t h = tv_export_alloc(&table, (void*)(uintptr_t)(0x1000 + i));
        held[i].handle = h;
        assert(tv_export_capture_owner_lease(&table, h, &held[i].generation));
        while (table.next_slot < TV_EXPORT_GROUP_SIZE) {
            uint32_t extra = tv_export_alloc(&table, (void*)0x2000);
            tv_export_release(&table, extra, tv_export_handle_generation(&table, extra));
        }
    }
    uint32_t roots = 0;
    tv_export_mark_roots(&table, count_root, &roots);
    assert(roots == HELD && tv_export_live_count(&table) == HELD);
    assert(tv_export_dir_count(tv_export_dir_get(&table)) == 4);
    tv_export_control* lease = table.control;
    tv_export_release_batch_control(lease, held, HELD);
    tv_export_control_release_many(lease, HELD);
    assert(tv_export_table_is_empty(&table));
    uint32_t h = tv_export_alloc(&table, (void*)0x3000);
    uint32_t generation = tv_export_handle_generation(&table, h);
    uint32_t reused = 0;
    while (reused < HELD && held[reused].handle != h) reused++;
    assert(reused < HELD && generation != held[reused].generation);
    tv_export_release_control(lease, held[reused].handle, held[reused].generation);
    assert(tv_export_live_count(&table) == 1);
    tv_export_release(&table, h, generation);
    roots = 0;
    tv_export_mark_roots(&table, count_root, &roots);
    assert(roots == 0 && tv_export_dir_count(tv_export_dir_get(&table)) == 4);
    tv_export_table_destroy(&table);
}

static void deferred_first_export(void) {
    tv_export_table src, dst;
    tv_export_table_init_lazy(&src);
    assert(!src.control && tv_export_table_is_empty(&src));
    tv_export_mark_roots(&src, NULL, NULL);
    assert(!tv_export_capture_lease(&src, 1, NULL));
    tv_export_table_move_from(&dst, &src);
    assert(!dst.control && !src.control);
    tv_export_table_destroy(&src);
    uint32_t h = tv_export_alloc(&dst, (void*)0x1000);
    uint32_t gen;
    tv_export_control* lease = tv_export_capture_owner_lease(&dst, h, &gen);
    assert(lease && lease == dst.control && gen);
    assert(tv_export_live_count(&dst) == 1);
    tv_export_table_move_from(&src, &dst);
    assert(atomic_load(&lease->current_table) == &src);
    tv_export_release_control(lease, h, gen);
    assert(tv_export_table_is_empty(&src));
    tv_export_table_destroy(&src);
    tv_export_table_destroy(&dst);
    tv_export_control_release(lease);
}

int main(void) {
    deferred_first_export();
    move_and_generation();
    concurrent_batches();
    generation_exhaustion();
    concurrent_move_releases();
    owner_credits();
    concurrent_owner_reuse();
    sparse_group_roots();
    puts("slot group lifetime: move, stale generation, late release, concurrent batches, credit transfer: OK");
    return 0;
}
