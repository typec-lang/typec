#ifndef TV_SPEC_ASSERT_H
#define TV_SPEC_ASSERT_H

#include "tv_chaos.h"


#ifdef TV_SPEC_ASSERTIONS

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>

typedef struct {
    _Atomic uint64_t pre_count;
    _Atomic uint64_t post_count;
    _Atomic uint64_t linpt_count;
} tv_spec_counter;

typedef enum {
    SPEC_SEND_HANDOFF,
    SPEC_SEND_HANDOFF_SEL,
    SPEC_SEND_BUFFER,
    SPEC_SEND_BLOCK,
    SPEC_SEND_CLOSED,
    SPEC_RECV_BUF_BACKFILL,
    SPEC_RECV_BUF_BACKFILL_SEL,
    SPEC_RECV_BUF_NOBF,
    SPEC_RECV_HANDOFF,
    SPEC_RECV_HANDOFF_SEL,
    SPEC_RECV_BLOCK,
    SPEC_RECV_CLOSED,
    SPEC_CLOSE,
    SPEC_SEL_FAST_SEND,
    SPEC_SEL_FAST_SEND_BUF,
    SPEC_SEL_FAST_RECV_BUF_NOBF,
    SPEC_SEL_FAST_RECV_BUF_BF,
    SPEC_SEL_FAST_RECV_BUF_BF_SEL,
    SPEC_SEL_FAST_RECV_HO,
    SPEC_SEL_DEFAULT,
    SPEC_SEL_ALL_CLOSED,
    SPEC_SEL_BLOCK,
    SPEC_SEL_TOCTOU_RECV_BUF,
    SPEC_SEL_TOCTOU_RECV_HO,
    SPEC_SEL_TOCTOU_SEND_BUF,
    SPEC_SEL_TOCTOU_SEND_HO,
    SPEC_SEL_TOCTOU_ROLLBACK,
    SPEC_SEL_SELF_RECOVER,
    SPEC_SEL_DELIVER_PENDING,
    SPEC_KILL_PROCESS,
    SPEC_KILL_DIE,
    SPEC_PROC_DIE,
    SPEC_STALE_CLEANUP,
    SPEC_DISPATCH,
    SPEC__COUNT
} tv_spec_id;

static _Atomic uint64_t tv_spec_counters[SPEC__COUNT * 3];

#define TV_SPEC_PRE(id, cond) do { \
    atomic_fetch_add_explicit(&tv_spec_counters[(id) * 3 + 0], 1, memory_order_relaxed); \
    if (!(cond)) { \
        fprintf(stderr, "SPEC_PRE FAIL: %s at %s:%d\n  condition: %s\n", \
                #id, __FILE__, __LINE__, #cond); \
        abort(); \
    } \
} while (0)

#define TV_SPEC_POST(id, cond) do { \
    atomic_fetch_add_explicit(&tv_spec_counters[(id) * 3 + 1], 1, memory_order_relaxed); \
    if (!(cond)) { \
        fprintf(stderr, "SPEC_POST FAIL: %s at %s:%d\n  condition: %s\n", \
                #id, __FILE__, __LINE__, #cond); \
        abort(); \
    } \
} while (0)

#define TV_SPEC_LINPT(id) do { \
    atomic_fetch_add_explicit(&tv_spec_counters[(id) * 3 + 2], 1, memory_order_relaxed); \
} while (0)

static inline void tv_spec_report(void) {
    static const char* names[] = {
        "A_SEND_HANDOFF", "A_SEND_HANDOFF_SEL", "A_SEND_BUFFER",
        "A_SEND_BLOCK", "A_SEND_CLOSED",
        "A_RECV_BUF_BACKFILL", "A_RECV_BUF_BACKFILL_SEL", "A_RECV_BUF_NOBF",
        "A_RECV_HANDOFF", "A_RECV_HANDOFF_SEL", "A_RECV_BLOCK", "A_RECV_CLOSED",
        "A_CLOSE",
        "A_SEL_FAST_SEND", "A_SEL_FAST_SEND_BUF",
        "A_SEL_FAST_RECV_BUF_NOBF", "A_SEL_FAST_RECV_BUF_BF",
        "A_SEL_FAST_RECV_BUF_BF_SEL", "A_SEL_FAST_RECV_HO",
        "A_SEL_DEFAULT", "A_SEL_ALL_CLOSED", "A_SEL_BLOCK",
        "A_SEL_TOCTOU_RECV_BUF", "A_SEL_TOCTOU_RECV_HO",
        "A_SEL_TOCTOU_SEND_BUF", "A_SEL_TOCTOU_SEND_HO",
        "A_SEL_TOCTOU_ROLLBACK",
        "A_SEL_SELF_RECOVER", "A_SEL_DELIVER_PENDING",
        "A_KILL_PROCESS", "A_KILL_DIE", "A_PROC_DIE", "A_STALE_CLEANUP",
        "A_DISPATCH"
    };
    fprintf(stderr, "\n=== Spec Assertion Coverage ===\n");
    for (int i = 0; i < SPEC__COUNT; i++) {
        uint64_t pre  = atomic_load_explicit(&tv_spec_counters[i*3+0], memory_order_relaxed);
        uint64_t post = atomic_load_explicit(&tv_spec_counters[i*3+1], memory_order_relaxed);
        uint64_t lp   = atomic_load_explicit(&tv_spec_counters[i*3+2], memory_order_relaxed);
        if (pre || post || lp) {
            fprintf(stderr, "  %-28s  pre=%5llu  post=%5llu  linpt=%5llu\n",
                    names[i], (unsigned long long)pre, (unsigned long long)post,
                    (unsigned long long)lp);
        }
    }
    fprintf(stderr, "===============================\n");
}

#else

#define TV_SPEC_PRE(id, cond)  ((void)0)
#define TV_SPEC_POST(id, cond) ((void)0)
#define TV_SPEC_LINPT(id)      ((void)0)
static inline void tv_spec_report(void) {}

#endif

#endif
