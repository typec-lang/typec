#include "../tvgc_core.h"
#include "../tvgc_huge.h"
#include "../tv_time.h"
#include "../tv_thread.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <mach/mach.h>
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

#define U TVGC_ARENA_SIZE

static void done(int before) { printf("   %s\n", failures == before ? "ok" : "failed"); }

static void* owner_of(int k) { return (void*)(uintptr_t)(0x1000 + k); }

static void* take(tvgc_huge_table* t, int k, size_t units) {
    void* p = tvgc_huge_alloc(t, owner_of(k), units * U - 64, 1);
    if (p) ((volatile uint8_t*)p)[64] = 1;
    return p;
}

static void give(tvgc_huge_table* t, int k) {
    tvgc_huge_release_all(t, owner_of(k));
}

static size_t span_units(void) {
    return atomic_load_explicit(&tvgc_huge_span, memory_order_relaxed) / U;
}

static void test_split(void) {
    int before = failures;
    printf("1. a smaller request is cut from a larger free run\n");
    tvgc_huge_table t = {0};
    void* a = take(&t, 1, 4);
    CHECK(a != NULL, "take of 4 units failed");
    give(&t, 1);
    void* b = take(&t, 2, 1);
    CHECK(b == a, "the 1-unit request did not come from the freed 4-unit run");
    void* c = take(&t, 3, 3);
    CHECK(c == (uint8_t*)a + U, "the remainder of the split was not reused for 3 units");
    CHECK(span_units() == 4, "the frontier moved (%zu units) although the runs fit", span_units());
    give(&t, 2); give(&t, 3);
    tvgc_huge_table_free(&t);
    done(before);
}

static void test_coalesce(void) {
    int before = failures;
    printf("2. free neighbours merge into one run\n");
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(64) == 0, "init failed");
    tvgc_huge_table t = {0};
    void* a = take(&t, 1, 1);
    void* b = take(&t, 2, 1);
    void* c = take(&t, 3, 1);
    void* d = take(&t, 4, 1);
    CHECK(a && b && c && d, "takes failed");
    CHECK(b == (uint8_t*)a + U && c == (uint8_t*)b + U, "frontier takes are not adjacent");
    give(&t, 1); give(&t, 3); give(&t, 2);
    void* e = take(&t, 5, 3);
    CHECK(e == a, "three freed neighbours did not merge into a 3-unit run (got %p, want %p)", e, a);
    CHECK(span_units() == 4, "the frontier moved to %zu units", span_units());
    give(&t, 4); give(&t, 5);
    tvgc_huge_table_free(&t);
    done(before);
}

static void test_frontier_shrinks(void) {
    int before = failures;
    printf("3. an idle run at the top gives the frontier back\n");
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(64) == 0, "init failed");
    tvgc_huge_table t = {0};
    void* a = take(&t, 1, 2);
    void* b = take(&t, 2, 5);
    CHECK(a && b, "takes failed");
    CHECK(span_units() == 7, "frontier %zu, want 7", span_units());
    give(&t, 2);
    tvgc_huge_purge();
    CHECK(span_units() == 7, "a warm run shrank the frontier at once (%zu)", span_units());
    tv_sleep_us(15000);
    tvgc_huge_purge();
    CHECK(span_units() == 2, "the idle top run did not shrink the frontier (%zu, want 2)", span_units());
    void* c = take(&t, 3, 1);
    CHECK(c == (uint8_t*)a + 2 * U, "the next take did not start at the new frontier");
    give(&t, 1); give(&t, 3);
    tvgc_huge_table_free(&t);
    done(before);
}

static void test_cold_reuse(void) {
    int before = failures;
    printf("4. a run released after idling is reused and writable\n");
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(64) == 0, "init failed");
    tvgc_huge_table t = {0};
    void* a = take(&t, 1, 3);
    void* b = take(&t, 2, 1);
    CHECK(a && b, "takes failed");
    memset(a, 0x77, 3 * U);
    give(&t, 1);
    tv_sleep_us(15000);
    tvgc_huge_purge();
    void* c = take(&t, 3, 2);
    CHECK(c == a, "the cold run was not reused first (got %p, want %p)", c, a);
    memset(c, 0x11, 2 * U);
    CHECK(((uint8_t*)c)[U + 5] == 0x11, "a reused cold extent is not writable");
    void* d = take(&t, 4, 1);
    CHECK(d == (uint8_t*)a + 2 * U, "the cold remainder was not reused");
    give(&t, 2); give(&t, 3); give(&t, 4);
    tvgc_huge_table_free(&t);
    done(before);
}

static void test_growing_object(void) {
    int before = failures;
    printf("5. an object that grows by one unit per step stays near its own size\n");
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(0) == 0, "init failed");
    tvgc_huge_table t = {0};
    const int N = 800;
    size_t peak = 0;
    for (int k = 1; k <= N; k++) {
        void* p = take(&t, k, (size_t)k);
        if (!p) { CHECK(0, "take of %d units failed: the span ran out", k); break; }
        if (k > 1) give(&t, k - 1);
        if (span_units() > peak) peak = span_units();
    }
    size_t last_live = (size_t)N;
    printf("   frontier peak %zu units for a %zu-unit live object (ratio %.2f)\n",
           peak, last_live, (double)peak / (double)last_live);
    CHECK(peak <= 4 * last_live, "frontier peak %zu units, want at most 4x the %zu live units",
          peak, last_live);
    give(&t, N);
    tvgc_huge_table_free(&t);
    done(before);
}

static void test_exhaustion_is_refused(void) {
    int before = failures;
    printf("6. a span that is really full refuses instead of overrunning\n");
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(8) == 0, "init failed");
    tvgc_huge_table t = {0};
    void* a = take(&t, 1, 5);
    void* b = take(&t, 2, 4);
    CHECK(a != NULL, "first take failed");
    CHECK(b == NULL, "a take beyond the span succeeded");
    void* c = take(&t, 3, 3);
    CHECK(c != NULL, "the remaining 3 units were refused");
    give(&t, 1); give(&t, 3);
    tvgc_huge_table_free(&t);
    done(before);
}

#if !defined(__APPLE__)
static size_t resident_pages(const void* p, size_t bytes) {
#if defined(_WIN32)
    (void)p; (void)bytes;
    return (size_t)-1;
#else
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return (size_t)-1;
    size_t n = (bytes + (size_t)page - 1) / (size_t)page;
    unsigned char* vec = malloc(n);
    if (!vec) return (size_t)-1;
    size_t resident = (size_t)-1;
    if (mincore((void*)p, bytes, vec) == 0) {
        resident = 0;
        for (size_t k = 0; k < n; k++) resident += vec[k] & 1;
    }
    free(vec);
    return resident;
#endif
}
#endif

#if defined(__APPLE__)
static size_t footprint_bytes(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS)
        return (size_t)-1;
    return (size_t)info.phys_footprint;
}
#endif

static void test_merge_into_released_run(void) {
    printf("7. a block freed next to a released run gets its pages released too\n");
    int before = failures;
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(64) == 0, "init failed");
    tvgc_huge_table t = {0};
    void* a = take(&t, 1, 4);
    void* b = take(&t, 2, 4);
    void* c = take(&t, 3, 1);
    CHECK(a && b && c, "takes failed");
    memset(a, 0x55, 8 * U);
#if defined(__APPLE__)
    size_t footprint_before = footprint_bytes();
#endif
    give(&t, 1);
    tv_sleep_us(15000);
    tvgc_huge_purge();
    give(&t, 2);
    tv_sleep_us(15000);
    tvgc_huge_purge();
#if defined(__APPLE__)
    size_t footprint_after = footprint_bytes();
    if (footprint_before != (size_t)-1 && footprint_after != (size_t)-1)
        CHECK(footprint_before >= footprint_after + 7 * U,
              "the footprint fell by %zd KiB after the purge, want at least %zu KiB",
              ((ssize_t)footprint_before - (ssize_t)footprint_after) / 1024, (size_t)(7 * U) / 1024);
#else
    size_t resident = resident_pages(a, 8 * U);
    if (resident != (size_t)-1)
        CHECK(resident == 0, "the merged run still has %zu pages resident after the purge", resident);
#endif
    void* d = take(&t, 4, 8);
    CHECK(d == a, "the merged run was not reused as a whole (got %p, want %p)", d, a);
    memset(d, 0x22, 8 * U);
    give(&t, 3); give(&t, 4);
    tvgc_huge_table_free(&t);
    done(before);
}

static void test_top_run_grows_into_frontier(void) {
    printf("8. a free run at the top is extended instead of refused\n");
    int before = failures;
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(8) == 0, "init failed");
    tvgc_huge_table t = {0};
    void* a = take(&t, 1, 2);
    void* b = take(&t, 2, 3);
    CHECK(a && b, "takes failed");
    give(&t, 2);
    void* c = take(&t, 3, 6);
    CHECK(c == b, "the 3-unit top run was not extended to 6 (got %p, want %p)", c, b);
    CHECK(span_units() == 8, "frontier %zu, want 8", span_units());
    CHECK(take(&t, 4, 1) == NULL, "a take beyond a full span succeeded");
    give(&t, 1); give(&t, 3);
    tvgc_huge_table_free(&t);
    done(before);
}

static void test_failed_init_is_not_retried(void) {
    printf("9. a reservation that failed is not tried again until destroy\n");
    int before = failures;
    tvgc_huge_destroy();
    size_t too_many = ((size_t)1 << 62) / TVGC_ARENA_SIZE;
    CHECK(tvgc_huge_init(too_many) != 0, "a 4 EiB reservation succeeded");
    CHECK(tvgc_huge_init(0) != 0, "the default reservation was tried after a failure");
    tvgc_huge_table t = {0};
    CHECK(take(&t, 1, 1) == NULL, "a take succeeded without a reservation");
    tvgc_huge_table_free(&t);
    tvgc_huge_destroy();
    CHECK(tvgc_huge_init(64) == 0, "re-init after destroy failed");
    done(before);
}

int main(void) {
    printf("Type-V GC — huge extents: split, coalesce, shrink, release\n\n");
    CHECK(tvgc_huge_init(64) == 0, "init failed");
    test_split();
    test_coalesce();
    test_frontier_shrinks();
    test_cold_reuse();
    test_growing_object();
    test_exhaustion_is_refused();
    test_merge_into_released_run();
    test_top_run_grows_into_frontier();
    test_failed_init_is_not_retried();
    tvgc_huge_destroy();
    printf("\n%s\n", failures ? "FAILED" : "All huge checks passed");
    return failures ? 1 : 0;
}
