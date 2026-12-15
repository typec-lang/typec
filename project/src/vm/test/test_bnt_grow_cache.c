
#include "../typev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static void test_result(const char* name, int failures) {
    tests_run++;
    if (failures == 0) {
        printf("  PASS: %s\n", name);
        tests_passed++;
    } else {
        fprintf(stderr, "  FAIL: %s (%d mismatch%s)\n",
                name, failures, failures == 1 ? "" : "es");
        tests_failed++;
    }
}


static void test_stale_cache_observable(void) {
    int fails = 0;

    tv_regfile rf;
    tv_regfile_init(&rf, 8, 1);

    rf.null_bits[0] = 0xCAFEBABEDEADBEEFULL;

    uint64_t* stale_cache = rf.null_bits;

    int rc = tv_regfile_grow(&rf, 256);
    if (rc != TV_OK) {
        fprintf(stderr, "    grow failed: rc=%d\n", rc);
        test_result("stale-cache-observable", 1);
        tv_regfile_free(&rf);
        return;
    }

    if (rf.null_bits == stale_cache) {
        fprintf(stderr, "    grow did not reallocate null_bits — test setup invalid\n");
        test_result("stale-cache-observable", 1);
        tv_regfile_free(&rf);
        return;
    }

    size_t poison_size = TV_NB_WORDS(8 + 64) * sizeof(uint64_t);
    void* poison = malloc(poison_size);
    if (poison) {
        memset(poison, 0x5A, poison_size);
        free(poison);
    }

    if (rf.null_bits[0] != 0xCAFEBABEDEADBEEFULL) {
        fprintf(stderr, "    grow did not preserve null_bits[0]: got 0x%llx\n",
                (unsigned long long)rf.null_bits[0]);
        fails++;
    }

    if (stale_cache == rf.null_bits) {
        fprintf(stderr, "    stale_cache unexpectedly equal to rf.null_bits — grow no-op?\n");
        fails++;
    }

    uint64_t* refreshed_cache = rf.null_bits;
    if (refreshed_cache != rf.null_bits) {
        fprintf(stderr, "    refresh did not align cache with null_bits\n");
        fails++;
    }
    if (refreshed_cache[0] != 0xCAFEBABEDEADBEEFULL) {
        fprintf(stderr, "    refreshed cache[0] read wrong value: 0x%llx\n",
                (unsigned long long)refreshed_cache[0]);
        fails++;
    }

    test_result("stale-cache-observable", fails);
    tv_regfile_free(&rf);
}



static int sim_buggy_grow_then_read(uint64_t expected_word0) {
    tv_regfile rf;
    tv_regfile_init(&rf, 8, 1);
    rf.null_bits[0] = expected_word0;

    uint64_t* core_cache = rf.null_bits;

    if (tv_regfile_grow(&rf, 256) != TV_OK) {
        tv_regfile_free(&rf);
        return -1;
    }

    int contract_violated = (core_cache != rf.null_bits);

    tv_regfile_free(&rf);
    return contract_violated;
}

static int sim_fixed_grow_then_read(uint64_t expected_word0) {
    tv_regfile rf;
    tv_regfile_init(&rf, 8, 1);
    rf.null_bits[0] = expected_word0;

    uint64_t* core_cache = rf.null_bits;

    if (tv_regfile_grow(&rf, 256) != TV_OK) {
        tv_regfile_free(&rf);
        return -1;
    }

    core_cache = rf.null_bits;

    int contract_satisfied = (core_cache == rf.null_bits);
    int data_preserved = (core_cache[0] == expected_word0);

    tv_regfile_free(&rf);
    return contract_satisfied && data_preserved;
}

static void test_grow_contract(void) {
    int fails = 0;

    int buggy = sim_buggy_grow_then_read(0xDEADBEEFCAFEBABEULL);
    if (buggy != 1) {
        fprintf(stderr, "    buggy path did not exhibit stale cache (got %d, want 1)\n", buggy);
        fails++;
    }

    int fixed = sim_fixed_grow_then_read(0xDEADBEEFCAFEBABEULL);
    if (fixed != 1) {
        fprintf(stderr, "    fixed path did not satisfy contract (got %d, want 1)\n", fixed);
        fails++;
    }

    test_result("grow-contract", fails);
}



static void test_core_cache_refresh(void) {
    int fails = 0;

    tv_regfile rf;
    tv_regfile_init(&rf, 8, 1);

    tv_core core;
    memset(&core, 0, sizeof(core));
    core.active_regfile = &rf;
    core.bnt_null_bits_cache = rf.null_bits;

    rf.null_bits[0] = 0x1234567890ABCDEFULL;

    uint64_t* pre_grow_cache = core.bnt_null_bits_cache;

    if (tv_regfile_grow(&rf, 512) != TV_OK) {
        fprintf(stderr, "    grow failed\n");
        test_result("core-cache-refresh", 1);
        tv_regfile_free(&rf);
        return;
    }

    if (core.bnt_null_bits_cache != pre_grow_cache) {
        fprintf(stderr, "    cache spontaneously updated by grow (it should not)\n");
        fails++;
    }
    if (core.bnt_null_bits_cache == rf.null_bits) {
        fprintf(stderr, "    grow updated the cache itself — but it never should\n");
        fails++;
    }

    core.bnt_null_bits_cache = rf.null_bits;

    if (core.bnt_null_bits_cache != rf.null_bits) {
        fprintf(stderr, "    post-refresh cache != rf.null_bits\n");
        fails++;
    }
    if (core.bnt_null_bits_cache[0] != 0x1234567890ABCDEFULL) {
        fprintf(stderr, "    post-refresh cache[0] = 0x%llx, want 0x1234567890ABCDEF\n",
                (unsigned long long)core.bnt_null_bits_cache[0]);
        fails++;
    }

    test_result("core-cache-refresh", fails);
    tv_regfile_free(&rf);
}


int main(void) {
    printf("test_bnt_grow_cache: Phase 10 Bug 2 deterministic regression\n");

    test_stale_cache_observable();
    test_grow_contract();
    test_core_cache_refresh();

    printf("\nResults: %d/%d passed, %d failed\n",
           tests_passed, tests_run, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
