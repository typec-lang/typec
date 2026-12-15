#include "../tvgc_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

static int failures = 0;

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            printf("  FAIL: ");                           \
            printf(__VA_ARGS__);                          \
            printf("   [%s:%d]\n", __FILE__, __LINE__);   \
            failures++;                                   \
        }                                                 \
    } while (0)

static uint64_t rs = 0x243F6A8885A308D3ull;
static uint64_t rng(void) { rs ^= rs<<13; rs ^= rs>>7; rs ^= rs<<17; return rs; }

static void test_init_and_alignment(void) {
    printf("1. every arena is aligned to its own size, inside the cage\n");
    CHECK(tvgc_cage_init(64) == 0, "cage init failed");
    CHECK(tvgc_cage_base != NULL, "no cage base");
    CHECK(((uintptr_t)tvgc_cage_base & (TVGC_ARENA_SIZE - 1)) == 0,
          "cage base %p is not arena-aligned", (void*)tvgc_cage_base);

    void* a[32];
    for (int i = 0; i < 32; i++) {
        a[i] = tvgc_cage_take();
        if (!a[i]) { CHECK(0, "cage ran out after %d arenas", i); break; }
        CHECK(((uintptr_t)a[i] & (TVGC_ARENA_SIZE - 1)) == 0,
              "arena %d at %p is not aligned", i, a[i]);
        CHECK(tvgc_in_cage(a[i]), "arena %d is not inside the cage", i);
        void* mid = (uint8_t*)a[i] + TVGC_ARENA_SIZE / 2;
        CHECK(tvgc_in_cage(mid), "an interior pointer left the cage");
        CHECK(tvgc_arena_of(mid) == a[i], "interior pointer masked to the wrong arena");
    }
    for (int i = 0; i < 32; i++) if (a[i]) tvgc_cage_give(a[i]);
    printf("   ok — 32 arenas, aligned, resolvable from their interiors\n");
}

static void test_recycling(void) {
    printf("2. returned arenas are recycled, and stop looking like arenas\n");
    size_t placed0, recycled0, inuse0;
    tvgc_cage_stats(&placed0, &recycled0, &inuse0);

    void* a = tvgc_cage_take();
    CHECK(a != NULL, "take failed");
    tvgc_arena_init((tvgc_arena*)a, (void*)0x1234, 1);
    CHECK(((tvgc_arena*)a)->magic == TVGC_ARENA_MAGIC, "init did not set magic");

    tvgc_cage_give(a);
    CHECK(((tvgc_arena*)a)->magic != TVGC_ARENA_MAGIC,
          "a returned arena still reads as a live arena — a stale pointer that "
          "masks onto it would be resolved");

    void* b = tvgc_cage_take();
    CHECK(b == a, "the cage did not reuse the returned arena");

    size_t placed1, recycled1, inuse1;
    tvgc_cage_stats(&placed1, &recycled1, &inuse1);
    CHECK(recycled1 > recycled0, "recycling was not counted");
    tvgc_cage_give(b);
    printf("   ok — reused, and the magic is scrubbed on return\n");
}

static void test_resolve_ownership(void) {
    printf("3. resolution rejects another collector's arena\n");
    tvgc mine, theirs;
    tvgc_core_init(&mine);
    tvgc_core_init(&theirs);

    void* a = tvgc_cage_take();
    CHECK(a != NULL, "take failed");
    tvgc_arena_init((tvgc_arena*)a, &theirs, 1);

    void* obj = (uint8_t*)a + TVGC_DATA_OFS;
    CHECK(tvgc_resolve(&theirs, obj) == (tvgc_arena*)a, "the owner cannot resolve it");
    CHECK(tvgc_resolve(&mine, obj) == NULL,
          "another collector resolved an arena it does not own");

    tvgc_cage_give(a);
    CHECK(tvgc_resolve(&theirs, obj) == NULL, "a returned arena still resolves");

    tvgc_core_destroy(&mine);
    tvgc_core_destroy(&theirs);
    printf("   ok — owner resolves, non-owner does not, freed does not\n");
}

static void test_unplaced_slots(void) {
    printf("4. cage addresses that hold no arena read as nothing\n");
    tvgc gc; tvgc_core_init(&gc);

    void* a = tvgc_cage_take();
    void* b = tvgc_cage_take();
    CHECK(a && b, "take failed");
    tvgc_cage_give(b);

    void* probe = (uint8_t*)b + TVGC_DATA_OFS;
    CHECK(tvgc_in_cage(probe), "the slot left the cage when it was returned");
    CHECK(tvgc_resolve(&gc, probe) == NULL, "an empty cage slot resolved");

    tvgc_cage_give(a);
    tvgc_core_destroy(&gc);
    printf("   ok — mapped, readable, and correctly not an arena\n");
}

static void test_hostile_pointers(void) {
    printf("5. arbitrary non-GC words neither crash nor resolve\n");
    tvgc gc; tvgc_core_init(&gc);

    void* real = tvgc_cage_take();
    CHECK(real != NULL, "take failed");
    tvgc_arena_init((tvgc_arena*)real, &gc, 1);

    int on_stack = 0;
    void* heap = malloc(64);
    char* big = (char*)malloc(1 << 20);

    const void* hostile[] = {
        NULL, &on_stack, heap, big, big + (1 << 20) - 1,
        (void*)(uintptr_t)1, (void*)(uintptr_t)0xF, (void*)(uintptr_t)4096,
        (void*)(uintptr_t)-1, (void*)(uintptr_t)0x7FFFFFFFFFFFull,
        (void*)&test_hostile_pointers, (void*)&failures,
    };

    int resolved = 0;
    for (unsigned i = 0; i < sizeof hostile / sizeof hostile[0]; i++)
        if (tvgc_resolve(&gc, hostile[i]) != NULL) resolved++;
    CHECK(resolved == 0, "%d hostile pointers resolved to an arena", resolved);

    for (int i = 0; i < 2000000; i++) {
        void* p = (void*)(uintptr_t)rng();
        if (tvgc_resolve(&gc, p) != NULL) {
            if (tvgc_arena_of(p) != real) { CHECK(0, "a random word resolved"); break; }
        }
    }

    CHECK(tvgc_resolve(&gc, (uint8_t*)real + TVGC_DATA_OFS) == (tvgc_arena*)real,
          "the resolver rejects a genuine arena");

    free(heap); free(big);
    tvgc_cage_give(real);
    tvgc_core_destroy(&gc);
    printf("   ok — 2,000,012 hostile probes, no crash, no false resolution\n");
}

static void test_exhaustion(void) {
    printf("6. a full cage refuses rather than overruns\n");
    size_t taken = 0;
    void** v = (void**)malloc(sizeof(void*) * 4096);
    for (;;) {
        void* a = tvgc_cage_take();
        if (!a) break;
        if (taken < 4096) v[taken] = a;
        taken++;
        if (taken > 4096) { CHECK(0, "cage never refused"); break; }
    }
    CHECK(taken > 0, "cage refused immediately");
    for (size_t i = 0; i < taken && i < 4096; i++) tvgc_cage_give(v[i]);
    free(v);
    printf("   ok — refused cleanly after %zu arenas\n", taken);
}

#if !defined(_WIN32)
static long smaps_kb(const char* key) {
    FILE* f = fopen("/proc/self/smaps_rollup", "r");
    if (!f) return -1;
    char line[256];
    long val = -1;
    size_t klen = strlen(key);
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, key, klen) == 0) { val = strtol(line + klen, NULL, 10); break; }
    }
    fclose(f);
    return val;
}
#endif

static void test_pool_cap_release(void) {
    printf("7. past the pool cap, a returned arena hands its pages back\n");
#if defined(_WIN32)
    printf("   skipped — no madvise on this platform\n");
#else
    tvgc_cage_destroy();
    CHECK(tvgc_cage_init(TVGC_CAGE_POOL_MAX + 8) == 0, "cage re-init failed");

    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) page = 4096;
    size_t n = TVGC_CAGE_POOL_MAX + 1;
    void** v = (void**)malloc(sizeof(void*) * n);
    CHECK(v != NULL, "malloc failed");
    if (!v) return;
    for (size_t i = 0; i < n; i++) {
        v[i] = tvgc_cage_take();
        if (!v[i]) { CHECK(0, "cage ran out after %zu arenas", i); n = i; break; }
        ((volatile uint8_t*)v[i])[2 * page] = 1;
    }
    if (n == 0) { free(v); return; }
    memset((uint8_t*)v[n - 1] + page, 0x5A, TVGC_ARENA_SIZE - (size_t)page);

    size_t ok0, fail0, ok1, fail1;
    tvgc_cage_advise_stats(&ok0, &fail0);
    long lazy0 = smaps_kb("LazyFree:");
    for (size_t i = 0; i < n; i++) tvgc_cage_give(v[i]);
    tvgc_cage_advise_stats(&ok1, &fail1);
    long lazy1 = smaps_kb("LazyFree:");

    CHECK(ok1 - ok0 == 1, "%zu arenas advised past the cap, want 1", ok1 - ok0);
    CHECK(fail1 == fail0, "madvise failed %zu times", fail1 - fail0);
    long want_kb = (long)((TVGC_ARENA_SIZE - (size_t)page) / 1024) / 4;
    if (lazy0 >= 0 && lazy1 >= 0) {
        CHECK(lazy1 - lazy0 > 0, "LazyFree did not grow; the kernel did not mark the pages");
        if (lazy1 - lazy0 < want_kb)
            printf("   (LazyFree grew by only %ld kB of %ld advised; the counter is batched per CPU)\n",
                   lazy1 - lazy0, (long)((TVGC_ARENA_SIZE - (size_t)page) / 1024));
    } else {
        printf("   (no /proc/self/smaps_rollup here; the kernel-side check is skipped)\n");
    }

    void* r = tvgc_cage_take();
    CHECK(r == v[n - 1], "the pool did not hand the advised arena back first");
    tvgc_arena_init((tvgc_arena*)r, (void*)0x1, 1);
    CHECK(((tvgc_arena*)r)->magic == TVGC_ARENA_MAGIC, "an advised arena did not re-init");
    tvgc_cage_give(r);
    free(v);
    if (ok1 - ok0 == 1 && fail1 == fail0)
        printf("   ok — one arena advised, the kernel accepted it\n");
#endif
}

static void test_failed_init_is_not_retried(void) {
    printf("8. a reservation that failed is not tried again until destroy\n");
    tvgc_cage_destroy();
    size_t too_many = ((size_t)1 << 62) / TVGC_ARENA_SIZE;
    CHECK(tvgc_cage_init(too_many) != 0, "a 4 EiB reservation succeeded");
    CHECK(tvgc_cage_init(0) != 0, "the default reservation was tried after a failure");
    CHECK(tvgc_cage_take() == NULL, "a take succeeded without a reservation");
    tvgc_cage_destroy();
    CHECK(tvgc_cage_init(64) == 0, "re-init after destroy failed");
    CHECK(tvgc_cage_take() != NULL, "a take failed after re-init");
    printf("   ok\n");
}

int main(void) {
    printf("Type-V GC — arena cage and pointer resolution\n\n");
    test_init_and_alignment();
    test_recycling();
    test_resolve_ownership();
    test_unplaced_slots();
    test_hostile_pointers();
    test_exhaustion();
    test_pool_cap_release();
    test_failed_init_is_not_retried();
    tvgc_cage_destroy();
    printf("\n%s\n", failures ? "FAILED" : "All cage checks passed");
    return failures ? 1 : 0;
}
