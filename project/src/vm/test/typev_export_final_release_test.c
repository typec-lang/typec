#include "tv_export.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>

static tv_export_table table;
static tv_export_control* lease;
static uint32_t handle, generation;
static _Atomic int paused, resume_release, observer_started, observer_done, armed;

void tv_export_test_after_decrement(void) {
    if (!atomic_load_explicit(&armed, memory_order_acquire)) return;
    atomic_store_explicit(&paused, 1, memory_order_release);
    while (!atomic_load_explicit(&resume_release, memory_order_acquire))
        tv_thread_yield();
}
static void* releaser(void* unused) {
    (void)unused;
    tv_export_release_control(lease, handle, generation);
    return NULL;
}
static void* observer(void* unused) {
    (void)unused;
    atomic_store_explicit(&observer_started, 1, memory_order_release);
    assert(tv_export_table_is_empty(&table));
    tv_export_table_destroy(&table);
    assert(atomic_load_explicit(&lease->dir, memory_order_acquire));
    atomic_store_explicit(&observer_done, 1, memory_order_release);
    return NULL;
}
int main(void) {
    tv_export_table_init(&table);
    handle = tv_export_alloc(&table, (void*)0x1000);
    lease = tv_export_capture_owner_lease(&table, handle, &generation);
    tv_export_release_item rest[TV_EXPORT_GROUP_SIZE - 2];
    for (uint32_t i = 0; i < TV_EXPORT_GROUP_SIZE - 2; i++) {
        uint32_t h = tv_export_alloc(&table, (void*)(uintptr_t)(0x1100 + i));
        rest[i] = (tv_export_release_item){h, tv_export_handle_generation(&table, h)};
    }
    tv_export_release_batch_control(lease, rest, TV_EXPORT_GROUP_SIZE - 2);
    atomic_store_explicit(&armed, 1, memory_order_release);
    tv_thread_t releasing, observing;
    assert(!tv_thread_create(&releasing, releaser, NULL, 0));
    while (!atomic_load_explicit(&paused, memory_order_acquire)) tv_thread_yield();
    assert(tv_export_live_count(&table) == 0);
    assert(!tv_thread_create(&observing, observer, NULL, 0));
    while (!atomic_load_explicit(&observer_started, memory_order_acquire)) tv_thread_yield();
    while (!atomic_load_explicit(&observer_done, memory_order_acquire)) tv_thread_yield();
    atomic_store_explicit(&resume_release, 1, memory_order_release);
    tv_thread_join(releasing, NULL);
    tv_thread_join(observing, NULL);
    tv_export_table_destroy(&table);
    tv_export_release_control(lease, handle, generation);
    tv_export_control_release(lease);
    puts("slot groups: storage survives empty-table teardown during final release: OK");
    return 0;
}
