
#ifndef TV_FUTEX_H
#define TV_FUTEX_H

#include <stdint.h>
#include <stdatomic.h>

#if defined(__APPLE__)


#define UL_COMPARE_AND_WAIT 1
#define ULF_WAKE_ALL        0x00000100
#define ULF_NO_ERRNO        0x01000000

extern int __ulock_wait(uint32_t operation, void *addr,
                        uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void *addr,
                        uint64_t wake_value);

static inline int tv_futex_wait(_Atomic uint32_t *addr, uint32_t expected,
                                uint32_t timeout_us) {
    int ret = __ulock_wait(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO,
                           (void *)addr, (uint64_t)expected, timeout_us);
    return (ret >= 0) ? 0 : -1;
}

static inline int tv_futex_wake_one(_Atomic uint32_t *addr) {
    __ulock_wake(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, (void *)addr, 0);
    return 0;
}

#elif defined(__linux__)

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>

static inline int tv_futex_wait(_Atomic uint32_t *addr, uint32_t expected,
                                uint32_t timeout_us) {
    if (timeout_us == 0) {
        long ret = syscall(SYS_futex, addr, FUTEX_WAIT | FUTEX_PRIVATE_FLAG,
                           expected, NULL, NULL, 0);
        return (ret == 0) ? 0 : -1;
    } else {
        struct timespec ts;
        ts.tv_sec  = timeout_us / 1000000u;
        ts.tv_nsec = (timeout_us % 1000000u) * 1000L;
        long ret = syscall(SYS_futex, addr, FUTEX_WAIT | FUTEX_PRIVATE_FLAG,
                           expected, &ts, NULL, 0);
        return (ret == 0) ? 0 : -1;
    }
}

static inline int tv_futex_wake_one(_Atomic uint32_t *addr) {
    syscall(SYS_futex, addr, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1,
            NULL, NULL, 0);
    return 0;
}

#elif defined(_WIN32)

#include <windows.h>

static inline int tv_futex_wait(_Atomic uint32_t *addr, uint32_t expected,
                                uint32_t timeout_us) {
    DWORD ms = (timeout_us == 0) ? INFINITE : (timeout_us / 1000u);
    if (timeout_us != 0 && ms == 0) ms = 1;
    BOOL ok = WaitOnAddress((volatile void *)addr, &expected,
                            sizeof(uint32_t), ms);
    return ok ? 0 : -1;
}

static inline int tv_futex_wake_one(_Atomic uint32_t *addr) {
    WakeByAddressSingle((void *)addr);
    return 0;
}

#else
#error "tv_futex.h: No futex implementation for this platform"
#endif

#define TV_PARK_AWAKE  0u
#define TV_PARK_PARKED 1u

#endif
