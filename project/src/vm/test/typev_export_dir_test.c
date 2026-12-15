#include "../tv_export.h"
#include "tv_thread.h"
#include <stdio.h>
#include <stdatomic.h>

#define N_EXPORTS (TV_EXPORT_PAGE_SIZE * 12)

static tv_export_table g_t;
static uint32_t g_handles[N_EXPORTS];
static uint32_t g_generations[N_EXPORTS];
static _Atomic uint32_t g_published = 0;
static _Atomic int g_owner_done = 0;

static void* owner_thread(void* arg) {
    (void)arg;
    for (uint32_t i = 0; i < N_EXPORTS; i++) {
        g_handles[i] = tv_export_alloc(&g_t, (void*)(uintptr_t)(0x1000 + i));
        g_generations[i] = tv_export_handle_generation(&g_t, g_handles[i]);
        if (g_handles[i] == TV_EXPORT_HANDLE_NONE) {
            fprintf(stderr, "alloc %u returned HANDLE_NONE\n", i);
            return (void*)1;
        }
        atomic_store_explicit(&g_published, i + 1, memory_order_release);
    }
    atomic_store_explicit(&g_owner_done, 1, memory_order_release);
    return NULL;
}

static void* clearer_thread(void* arg) {
    (void)arg;
    uint32_t next = 0;
    for (;;) {
        uint32_t avail = atomic_load_explicit(&g_published,
                                              memory_order_acquire);
        while (next < avail) {
            tv_export_release(&g_t, g_handles[next], g_generations[next]);
            next++;
        }
        if (next >= N_EXPORTS) break;
        if (atomic_load_explicit(&g_owner_done, memory_order_acquire)
            && next >= atomic_load_explicit(&g_published,
                                            memory_order_acquire))
            break;
    }
    return NULL;
}

int main(void) {
    tv_export_table_init(&g_t);

    tv_thread_t owner, clearer;
    tv_thread_create(&owner, owner_thread, NULL, 0);
    tv_thread_create(&clearer, clearer_thread, NULL, 0);

    void* owner_rc = NULL;
    tv_thread_join(owner, &owner_rc);
    tv_thread_join(clearer, NULL);
    if (owner_rc != NULL) return 1;

    if (!tv_export_table_is_empty(&g_t)) {
        fprintf(stderr, "table not empty after full clear: total_alive=%u\n",
                tv_export_live_count(&g_t));
        return 1;
    }

    for (uint32_t i = 0; i < N_EXPORTS; i += 97)
        tv_export_release(&g_t, g_handles[i], g_generations[i]);
    if (!tv_export_table_is_empty(&g_t)) {
        fprintf(stderr, "duplicate clears changed total_alive\n");
        return 1;
    }

    tv_export_table_destroy(&g_t);
    printf("export dir growth-vs-clear race: OK (%u exports, %u dup clears)\n",
           (unsigned)N_EXPORTS, (unsigned)(N_EXPORTS / 97 + 1));
    return 0;
}
