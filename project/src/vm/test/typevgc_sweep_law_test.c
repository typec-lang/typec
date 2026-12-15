#include "../tvgc_bitmap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...)                                       \
    do {                                                       \
        if (!(cond)) {                                         \
            printf("  FAIL: ");                                \
            printf(__VA_ARGS__);                               \
            printf("   [%s:%d]\n", __FILE__, __LINE__);        \
            failures++;                                        \
        }                                                      \
    } while (0)

static const char* state_name(int b, int m) {
    switch ((b ? 2 : 0) | (m ? 1 : 0)) {
        case TVGC_CELL_EXTENT: return "extent";
        case TVGC_CELL_FREE:   return "free";
        case TVGC_CELL_WHITE:  return "white";
        default:               return "black";
    }
}

static void test_transition_table(void) {
    printf("1. every cell state, both formulas\n");

    static const int major_b[2][2] = { {0,0}, {0,1} };
    static const int major_m[2][2] = { {0,1}, {1,0} };
    static const int minor_b[2][2] = { {0,0}, {0,1} };
    static const int minor_m[2][2] = { {0,1}, {1,1} };

    for (int b = 0; b <= 1; b++) {
        for (int m = 0; m <= 1; m++) {
            tvgc_bmword B = b ? ~(tvgc_bmword)0 : 0;
            tvgc_bmword M = m ? ~(tvgc_bmword)0 : 0;

            int gb = (int)(tvgc_sweep_block_word(B, M) & 1);
            int gm_major = (int)(tvgc_sweep_mark_word(B, M, 1) & 1);
            int gm_minor = (int)(tvgc_sweep_mark_word(B, M, 0) & 1);

            CHECK(gb == major_b[b][m], "major %s: block' %d want %d",
                  state_name(b, m), gb, major_b[b][m]);
            CHECK(gm_major == major_m[b][m], "major %s: mark' %d want %d",
                  state_name(b, m), gm_major, major_m[b][m]);
            CHECK(gb == minor_b[b][m], "minor %s: block' %d want %d",
                  state_name(b, m), gb, minor_b[b][m]);
            CHECK(gm_minor == minor_m[b][m], "minor %s: mark' %d want %d",
                  state_name(b, m), gm_minor, minor_m[b][m]);

            printf("   %-7s -> major %-7s  minor %-7s\n", state_name(b, m),
                   state_name(gb, gm_major), state_name(gb, gm_minor));
        }
    }

    tvgc_bmword one = 1;
    CHECK(tvgc_sweep_block_word(one, 0) == 0, "white must be freed");
    CHECK(tvgc_sweep_block_word(one, one) == one, "black must survive");
    CHECK(tvgc_sweep_mark_word(one, one, 1) == 0, "major must reset black to white");
    CHECK(tvgc_sweep_mark_word(one, one, 0) == one, "minor must keep black black");
}

static uint64_t rng_state = 88172645463325252ull;
static uint64_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static void test_word_parallel_equivalence(void) {
    printf("2. word-parallel form equals the per-bit definition\n");
    int bad = 0;
    for (int it = 0; it < 20000 && !bad; it++) {
        tvgc_bmword B = rng(), M = rng();
        for (int major = 0; major <= 1; major++) {
            tvgc_bmword nb = tvgc_sweep_block_word(B, M);
            tvgc_bmword nm = tvgc_sweep_mark_word(B, M, major);
            tvgc_bmword fr = tvgc_sweep_freed_word(B, M);
            for (int bit = 0; bit < TVGC_BM_WORD_BITS; bit++) {
                int b = (int)((B >> bit) & 1), m = (int)((M >> bit) & 1);
                int want_b = b & m;
                int want_m = major ? (b ^ m) : (b | m);
                int want_f = b & !m;
                if ((int)((nb >> bit) & 1) != want_b ||
                    (int)((nm >> bit) & 1) != want_m ||
                    (int)((fr >> bit) & 1) != want_f) {
                    CHECK(0, "bit %d of word differs (major=%d)", bit, major);
                    bad = 1;
                    break;
                }
            }
        }
    }
    if (!bad) printf("   ok — 20000 random word pairs, both formulas\n");
}

static size_t sweep_words_scalar_ref(tvgc_bmword* block, tvgc_bmword* mark,
                                     size_t nwords, int major) {
    size_t freed = 0;
    for (size_t i = 0; i < nwords; i++) {
        tvgc_bmword b = block[i], m = mark[i];
        for (int bit = 0; bit < TVGC_BM_WORD_BITS; bit++)
            if (((b >> bit) & 1) && !((m >> bit) & 1)) freed++;
        block[i] = b & m;
        mark[i]  = major ? (b ^ m) : (b | m);
    }
    return freed;
}

static void test_vector_matches_scalar(void) {
    printf("3. vector sweep equals the scalar reference\n");
#if TVGC_BM_SIMD
    printf("   (SIMD path compiled in)\n");
#else
    printf("   (no SIMD on this target — scalar tail only)\n");
#endif
    const size_t lens[] = { 0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 31, 64, 129 };

    for (unsigned li = 0; li < sizeof lens / sizeof lens[0]; li++) {
        size_t n = lens[li];
        for (int major = 0; major <= 1; major++) {
            tvgc_bmword *b1, *m1, *b2, *m2;
            b1 = (tvgc_bmword*)malloc((n ? n : 1) * sizeof(tvgc_bmword));
            m1 = (tvgc_bmword*)malloc((n ? n : 1) * sizeof(tvgc_bmword));
            b2 = (tvgc_bmword*)malloc((n ? n : 1) * sizeof(tvgc_bmword));
            m2 = (tvgc_bmword*)malloc((n ? n : 1) * sizeof(tvgc_bmword));
            if (!b1 || !m1 || !b2 || !m2) { CHECK(0, "oom"); return; }

            for (size_t i = 0; i < n; i++) {
                b1[i] = b2[i] = rng();
                m1[i] = m2[i] = rng();
            }

            size_t got  = tvgc_sweep_words(b1, m1, n, major);
            size_t want = sweep_words_scalar_ref(b2, m2, n, major);

            CHECK(got == want, "n=%zu major=%d: freed %zu want %zu", n, major, got, want);
            CHECK(n == 0 || memcmp(b1, b2, n * sizeof(tvgc_bmword)) == 0,
                  "n=%zu major=%d: block bitmap differs", n, major);
            CHECK(n == 0 || memcmp(m1, m2, n * sizeof(tvgc_bmword)) == 0,
                  "n=%zu major=%d: mark bitmap differs", n, major);

            free(b1); free(m1); free(b2); free(m2);
        }
    }
    printf("   ok — 14 lengths x 2 formulas, bitmaps and freed counts identical\n");
}

typedef struct { int b, m; int reachable; int traversals; } sim_obj;

static void sim_sweep(sim_obj* o, int major) {
    tvgc_bmword B = o->b ? 1 : 0, M = o->m ? 1 : 0;
    o->b = (int)(tvgc_sweep_block_word(B, M) & 1);
    o->m = (int)(tvgc_sweep_mark_word(B, M, major) & 1);
}

static void test_generational_schedule(void) {
    printf("4. generational behaviour, from the formula alone\n");

    const char* sched = "mmMmmmMmm";
    const int   die_after = 4;

    sim_obj live = { 1, 0, 1, 0 };
    sim_obj oldg = { 1, 0, 1, 0 };
    int resetting_sweeps = 0, freed_at = -1;

    for (int i = 0; sched[i]; i++) {
        int cyc = i + 1, major = sched[i] == 'M';
        if (major) resetting_sweeps++;

        sim_obj* os[2] = { &live, &oldg };
        for (int k = 0; k < 2; k++) {
            if (!os[k]->reachable) continue;
            if (os[k]->m) continue;
            os[k]->m = 1;
            os[k]->traversals++;
        }
        for (int k = 0; k < 2; k++) sim_sweep(os[k], major);

        if (!oldg.b && freed_at < 0) freed_at = cyc;
        CHECK(live.b == 1, "cycle %d: reachable object was freed", cyc);
        if (cyc == die_after) oldg.reachable = 0;
    }

    printf("   live object survived all %d cycles\n", (int)strlen(sched));
    CHECK(freed_at > 0, "old garbage was never reclaimed — the generational "
                        "failure that fires no assertion");
    if (freed_at > 0) {
        printf("   old garbage died cycle %d, reclaimed cycle %d (lag %d)\n",
               die_after, freed_at, freed_at - die_after);
        CHECK(freed_at > die_after, "reclaimed before it died?");
    }

    printf("   live object traversed %d times in %d cycles (%d resetting sweeps)\n",
           live.traversals, (int)strlen(sched), resetting_sweeps);
    CHECK(live.traversals == 1 + resetting_sweeps,
          "traversals %d, want %d — minors are not skipping on the mark bit",
          live.traversals, 1 + resetting_sweeps);
}

static void test_accessors(void) {
    printf("5. bit accessors agree with the word layout\n");
    const size_t NCELL = 512;
    tvgc_bmword bm[512 / TVGC_BM_WORD_BITS];
    memset(bm, 0, sizeof bm);

    for (size_t c = 0; c < NCELL; c += 7) tvgc_bm_set(bm, c);
    for (size_t c = 0; c < NCELL; c++)
        CHECK(tvgc_bm_test(bm, c) == (c % 7 == 0), "cell %zu set/test disagree", c);
    for (size_t c = 0; c < NCELL; c += 7) tvgc_bm_clear(bm, c);
    for (size_t c = 0; c < NCELL; c++)
        CHECK(tvgc_bm_test(bm, c) == 0, "cell %zu not cleared", c);
    printf("   ok\n");
}

int main(void) {
    printf("Type-V GC — bitmap sweep law\n\n");
    test_transition_table();
    test_word_parallel_equivalence();
    test_vector_matches_scalar();
    test_generational_schedule();
    test_accessors();

    printf("\n%s\n", failures ? "FAILED" : "All sweep-law checks passed");
    return failures ? 1 : 0;
}
