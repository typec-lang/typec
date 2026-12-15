
#ifndef TV_PACKED_STATE_H
#define TV_PACKED_STATE_H


#include <stdint.h>
#include <stdbool.h>
#include "tv_atomic128.h"
#include "tv_chaos.h"


typedef tv_u128        tv_packed_state_t;
typedef tv_atomic128_t atomic_packed_state_t;


/* bits   0-6   scheduling state
   bit    7     early completion
   bits   8-15  kill flags: bit 8 is TV_KILL_FATAL, bits 9-15 are reserved
   bits  16-23  destroy-claimed
   bits  24-31  reserved
   bits  32-63  select generation
   bits  64-127 token */
#define PS_SHIFT_KILL_FLAGS       8
#define PS_SHIFT_DESTROY_CLAIMED 16
#define PS_SHIFT_SELECT_GEN      32
#define PS_SHIFT_TOKEN           64

/* Every field below the token lives in the low half; the token is the high
   half exactly. Nothing straddles, so the masks are plain 64-bit values and
   the helpers need one implementation rather than one per platform. */
_Static_assert(PS_SHIFT_TOKEN == 64,
               "the token must occupy exactly the high 64 bits");

#define PS_MASK_STATE            ((uint64_t)0xFFu)
#define PS_MASK_DESTROY_CLAIMED  ((uint64_t)0xFFu << PS_SHIFT_DESTROY_CLAIMED)
#define PS_MASK_SELECT_GEN       ((uint64_t)0xFFFFFFFFu << PS_SHIFT_SELECT_GEN)


/* Bit 7 of the state byte: a completion arrived before its process parked. */
#define PS_STATE_EARLY           0x80u

static inline uint8_t ps_state(tv_packed_state_t ps) {
    return (uint8_t)(tv_u128_lo(ps) & 0x7F);
}

static inline bool ps_early(tv_packed_state_t ps) {
    return (tv_u128_lo(ps) & PS_STATE_EARLY) != 0;
}

static inline uint8_t ps_kill_flags(tv_packed_state_t ps) {
    return (uint8_t)((tv_u128_lo(ps) >> PS_SHIFT_KILL_FLAGS) & 0xFF);
}

static inline uint8_t ps_destroy_claimed(tv_packed_state_t ps) {
    return (uint8_t)((tv_u128_lo(ps) >> PS_SHIFT_DESTROY_CLAIMED) & 0xFF);
}

static inline uint32_t ps_select_gen(tv_packed_state_t ps) {
    return (uint32_t)((tv_u128_lo(ps) >> PS_SHIFT_SELECT_GEN) & 0xFFFFFFFF);
}

static inline uintptr_t ps_token(tv_packed_state_t ps) {
    return (uintptr_t)tv_u128_hi(ps);
}


static inline tv_packed_state_t tv_ps_make(uint8_t state, uint8_t kill_flags,
                                            uint8_t destroy_claimed,
                                            uint32_t select_gen, uintptr_t token) {
    uint64_t lo = (uint64_t)state;
    lo |= (uint64_t)kill_flags      << PS_SHIFT_KILL_FLAGS;
    lo |= (uint64_t)destroy_claimed << PS_SHIFT_DESTROY_CLAIMED;
    lo |= (uint64_t)select_gen      << PS_SHIFT_SELECT_GEN;
    return tv_u128_make(lo, (uint64_t)token);
}


static inline tv_packed_state_t ps_set_state(tv_packed_state_t ps, uint8_t state) {
    return tv_u128_make((tv_u128_lo(ps) & ~PS_MASK_STATE) | (uint64_t)state,
                        tv_u128_hi(ps));
}

static inline tv_packed_state_t ps_or_kill_flags(tv_packed_state_t ps, uint8_t flags) {
    return tv_u128_make(tv_u128_lo(ps) | ((uint64_t)flags << PS_SHIFT_KILL_FLAGS),
                        tv_u128_hi(ps));
}

static inline tv_packed_state_t ps_set_destroy_claimed(tv_packed_state_t ps, uint8_t claimed) {
    return tv_u128_make((tv_u128_lo(ps) & ~PS_MASK_DESTROY_CLAIMED)
                            | ((uint64_t)claimed << PS_SHIFT_DESTROY_CLAIMED),
                        tv_u128_hi(ps));
}

static inline tv_packed_state_t ps_set_select_gen(tv_packed_state_t ps, uint32_t gen) {
    return tv_u128_make((tv_u128_lo(ps) & ~PS_MASK_SELECT_GEN)
                            | ((uint64_t)gen << PS_SHIFT_SELECT_GEN),
                        tv_u128_hi(ps));
}

static inline tv_packed_state_t ps_inc_select_gen(tv_packed_state_t ps) {
    uint32_t gen = ps_select_gen(ps) + 1;
    return ps_set_select_gen(ps, gen);
}

static inline tv_packed_state_t ps_set_token(tv_packed_state_t ps, uintptr_t token) {
    return tv_u128_make(tv_u128_lo(ps), (uint64_t)token);
}


static inline bool tv_ps_cas(atomic_packed_state_t* target,
                              tv_packed_state_t* expected,
                              tv_packed_state_t desired) {
    return tv_a128_cas(target, expected, desired);
}

static inline bool tv_ps_cas_weak(atomic_packed_state_t* target,
                                   tv_packed_state_t* expected,
                                   tv_packed_state_t desired) {
    return tv_a128_cas_weak(target, expected, desired);
}

static inline tv_packed_state_t tv_ps_load(atomic_packed_state_t* target) {
    return tv_a128_load(target);
}

static inline void tv_ps_store(atomic_packed_state_t* target, tv_packed_state_t val) {
    tv_a128_store(target, val);
}

static inline tv_packed_state_t tv_ps_load_relaxed(atomic_packed_state_t* target) {
    return tv_a128_load_relaxed(target);
}


static inline tv_packed_state_t tv_ps_or_kill_flags(atomic_packed_state_t* target,
                                                     uint8_t bits) {
    tv_packed_state_t old = tv_ps_load(target);
    tv_packed_state_t desired;
    do {
        desired = ps_or_kill_flags(old, bits);
        if (tv_u128_eq(desired, old)) return old;
        TV_CHAOS_YIELD();
    } while (!tv_ps_cas_weak(target, &old, desired));
    return old;
}

#endif
