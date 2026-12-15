#ifndef TV_PS_TRANSITIONS_H
#define TV_PS_TRANSITIONS_H

#include "tv_packed_state.h"
#include "tv_chaos.h"
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

_Static_assert(TV_PROC_DEAD == 6, "included after tv_process_state");

static inline bool tv_ps_is_waiting(uint8_t s) {
    return s == TV_PROC_WAITING_CHAN || s == TV_PROC_WAITING_IO
        || s == TV_PROC_WAITING_JOIN || s == TV_PROC_WAITING_FD;
}

static inline void tv_ps_set_blind(atomic_packed_state_t* w, uint8_t to) {
    tv_packed_state_t old = tv_ps_load(w);
    tv_packed_state_t des;
    do { des = ps_set_state(old, to); TV_CHAOS_YIELD(); } while (!tv_ps_cas(w, &old, des));
}

static inline void tv_ps_dispatch(atomic_packed_state_t* w) {
    assert(ps_state(tv_ps_load(w)) == TV_PROC_READY && "dispatch expects READY");
    tv_ps_set_blind(w, TV_PROC_RUNNING);
}

static inline void tv_ps_preempt(atomic_packed_state_t* w) {
    assert(ps_state(tv_ps_load(w)) == TV_PROC_RUNNING && "preempt expects RUNNING");
    tv_ps_set_blind(w, TV_PROC_READY);
}

static inline bool tv_ps_park_on(atomic_packed_state_t* w, uint8_t waiting, uintptr_t token,
                                 bool set_token) {
    assert(tv_ps_is_waiting(waiting));
    tv_packed_state_t old = tv_ps_load(w);
    assert(ps_state(old) == TV_PROC_RUNNING && "park expects RUNNING");
    for (;;) {
        if (ps_kill_flags(old) & TV_KILL_FATAL) return false;
        tv_packed_state_t des = ps_set_state(old, waiting);
        if (set_token) des = ps_set_token(des, token);
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des)) return true;
    }
}

static inline bool tv_ps_park(atomic_packed_state_t* w, uint8_t waiting) {
    return tv_ps_park_on(w, waiting, 0, false);
}

static inline void tv_ps_unpark_self(atomic_packed_state_t* w, uint8_t to) {
    assert(tv_ps_is_waiting(ps_state(tv_ps_load(w))) && "unpark expects a waiting state");
    assert(to == TV_PROC_RUNNING || to == TV_PROC_READY);
    tv_ps_set_blind(w, to);
}

static inline void tv_ps_mark_dead(atomic_packed_state_t* w) {
    tv_packed_state_t cur = tv_ps_load(w);
    assert((ps_state(cur) == TV_PROC_RUNNING
            || (ps_state(cur) == TV_PROC_READY && (ps_kill_flags(cur) & TV_KILL_FATAL)))
           && "death expects RUNNING, or READY after a kill recovered the park");
    (void)cur;
    tv_ps_set_blind(w, TV_PROC_DEAD);
}

static inline bool tv_ps_claim(atomic_packed_state_t* w, uint8_t from, uint8_t to,
                               bool clear_token, tv_packed_state_t* seen) {
    tv_packed_state_t old = tv_ps_load(w);
    bool won = false;
    while (ps_state(old) == from) {
        tv_packed_state_t des = ps_set_state(old, to);
        if (clear_token) des = ps_set_token(des, 0);
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des)) { won = true; break; }
    }
    if (seen) *seen = old;
    return won;
}

static inline bool tv_ps_wake(atomic_packed_state_t* w, uint8_t waiting) {
    return tv_ps_claim(w, waiting, TV_PROC_READY, false, NULL);
}

static inline bool tv_ps_wake_on(atomic_packed_state_t* w, uint8_t waiting, uintptr_t token) {
    assert(tv_ps_is_waiting(waiting));
    tv_packed_state_t old = tv_ps_load(w);
    while (ps_state(old) == waiting && ps_token(old) == token) {
        tv_packed_state_t des = ps_set_state(old, TV_PROC_READY);
        des = ps_set_token(des, 0);
        TV_CHAOS_YIELD();
        if (tv_ps_cas_weak(w, &old, des)) return true;
    }
    return false;
}

static inline bool tv_ps_join_wake(atomic_packed_state_t* w, uintptr_t token) {
    return tv_ps_wake_on(w, TV_PROC_WAITING_JOIN, token);
}

static inline bool tv_ps_recover_if_killed(atomic_packed_state_t* w, uint8_t waiting,
                                           bool clear_token, tv_packed_state_t* seen) {
    tv_packed_state_t old = tv_ps_load(w);
    bool won = false;
    while ((ps_kill_flags(old) & TV_KILL_FATAL) && ps_state(old) == waiting) {
        tv_packed_state_t des = ps_set_state(old, TV_PROC_READY);
        if (clear_token) des = ps_set_token(des, 0);
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des)) { won = true; break; }
    }
    if (seen) *seen = old;
    return won;
}

static inline bool tv_ps_claim_destroy(atomic_packed_state_t* w) {
    tv_packed_state_t old = tv_ps_load(w);
    while (ps_destroy_claimed(old) == 0) {
        tv_packed_state_t des = ps_set_destroy_claimed(old, 1);
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des)) return true;
    }
    return false;
}

static inline void tv_ps_set_token(atomic_packed_state_t* w, uintptr_t token) {
    tv_packed_state_t old = tv_ps_load(w);
    tv_packed_state_t des;
    do { des = ps_set_token(old, token); TV_CHAOS_YIELD(); } while (!tv_ps_cas(w, &old, des));
}

static inline uint32_t tv_ps_arm_select(atomic_packed_state_t* w, uintptr_t token) {
    tv_packed_state_t old = tv_ps_load(w);
    tv_packed_state_t des;
    do {
        des = ps_inc_select_gen(old);
        des = ps_set_token(des, token);
        TV_CHAOS_YIELD();
    } while (!tv_ps_cas(w, &old, des));
    return ps_select_gen(des);
}

/* A peer may have resumed this process and parked it again. Only the
 * worker that recovers this exact attempt may use the select context. */
static inline bool tv_ps_recover_select(atomic_packed_state_t* w, uint32_t gen,
                                        uintptr_t token) {
    tv_packed_state_t old = tv_ps_load(w);
    while (ps_state(old) == TV_PROC_WAITING_CHAN &&
           ps_select_gen(old) == gen && ps_token(old) == token) {
        tv_packed_state_t des = ps_set_state(old, TV_PROC_RUNNING);
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des)) return true;
    }
    return false;
}

typedef enum tv_ps_select_claim {
    TV_PS_SELECT_WON,
    TV_PS_SELECT_STALE_GEN,
    TV_PS_SELECT_NOT_WAITING_SELF,
    TV_PS_SELECT_NOT_WAITING,
    TV_PS_SELECT_STALE_TOKEN,
} tv_ps_select_claim;

static inline tv_ps_select_claim tv_ps_claim_select(atomic_packed_state_t* w, uint32_t gen,
                                                    uintptr_t token, uint8_t* state_seen) {
    tv_packed_state_t old = tv_ps_load(w);
    for (;;) {
        uint8_t st = ps_state(old);
        if (state_seen) *state_seen = st;
        if (ps_select_gen(old) != gen) return TV_PS_SELECT_STALE_GEN;
        if (st != TV_PROC_WAITING_CHAN) {
            if ((st == TV_PROC_RUNNING || st == TV_PROC_READY) && ps_token(old) == token)
                return TV_PS_SELECT_NOT_WAITING_SELF;
            return TV_PS_SELECT_NOT_WAITING;
        }
        if (ps_token(old) != token) return TV_PS_SELECT_STALE_TOKEN;
        tv_packed_state_t des = ps_set_state(old, TV_PROC_READY);
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des)) return TV_PS_SELECT_WON;
    }
}

typedef enum tv_ps_deliver {
    TV_PS_NOT_DELIVERED,
    TV_PS_DELIVERED,
    TV_PS_MARKED_EARLY,
} tv_ps_deliver;

typedef enum tv_ps_fd_park {
    TV_PS_PARKED,
    TV_PS_TOOK_EARLY,
    TV_PS_KILLED,
} tv_ps_fd_park;

static inline tv_ps_deliver tv_ps_deliver_or_mark_early(atomic_packed_state_t* w, uintptr_t token) {
    tv_packed_state_t old = tv_ps_load(w);
    for (;;) {
        uint8_t st = ps_state(old);
        tv_packed_state_t des;
        if (st == TV_PROC_WAITING_FD) {
            if (ps_token(old) != token) return TV_PS_NOT_DELIVERED;
            des = ps_set_state(old, TV_PROC_READY);
            des = ps_set_token(des, 0);
        } else if (st == TV_PROC_RUNNING && !ps_early(old)) {
            des = ps_set_state(old, TV_PROC_RUNNING | PS_STATE_EARLY);
        } else {
            return TV_PS_NOT_DELIVERED;
        }
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des))
            return st == TV_PROC_WAITING_FD ? TV_PS_DELIVERED : TV_PS_MARKED_EARLY;
    }
}

static inline tv_ps_fd_park tv_ps_park_fd_unless_early(atomic_packed_state_t* w, uintptr_t token) {
    tv_packed_state_t old = tv_ps_load(w);
    assert(ps_state(old) == TV_PROC_RUNNING && "park expects RUNNING");
    for (;;) {
        if (ps_early(old)) {
            tv_packed_state_t des = ps_set_state(old, TV_PROC_READY);
            TV_CHAOS_YIELD();
            if (tv_ps_cas(w, &old, des)) return TV_PS_TOOK_EARLY;
            continue;
        }
        if (ps_kill_flags(old) & TV_KILL_FATAL) return TV_PS_KILLED;
        tv_packed_state_t des = ps_set_state(old, TV_PROC_WAITING_FD);
        des = ps_set_token(des, token);
        TV_CHAOS_YIELD();
        if (tv_ps_cas(w, &old, des)) return TV_PS_PARKED;
    }
}

#endif
