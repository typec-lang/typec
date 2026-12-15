
#ifndef TV_TEST_WATCHDOG_H
#define TV_TEST_WATCHDOG_H

/* The per-test watchdog some tests arm around a wait that could hang.
 *
 * On POSIX it is signal(SIGALRM) plus alarm(), exactly as the call sites spelled
 * it before this header. Windows has neither: there is no SIGALRM, and MSVC's
 * signal() accepts only six signal numbers and sends anything else to the
 * invalid-parameter handler, which kills the process outright — so faking the
 * number would turn a missing watchdog into a crash.
 *
 * Compiling it out there loses nothing, because the protection it provides is
 * already supplied from outside: tests/tools/vm-tests.sh bounds every test with
 * `timeout -s KILL $TV_TEST_TIMEOUT` (120 s by default) and reports a timeout
 * distinctly from a failure. Verified present and working in Git Bash on
 * Windows — GNU coreutils timeout, which the harness finds on PATH. If that
 * harness ever runs somewhere without a timeout tool it says so on stderr, and
 * that is the thing to fix rather than this. */

#if defined(_WIN32)

#define TV_TEST_ALARM_HANDLER(handler)     ((void)0)
#define TV_TEST_ALARM_SET(secs)            ((void)0)
#define TV_TEST_ALARM_RESTORE()            ((void)0)

#else

#include <signal.h>
#include <unistd.h>

#define TV_TEST_ALARM_HANDLER(handler)     signal(SIGALRM, (handler))
#define TV_TEST_ALARM_SET(secs)            alarm((unsigned)(secs))
#define TV_TEST_ALARM_RESTORE()            signal(SIGALRM, SIG_DFL)

#endif /* _WIN32 */

/* The two common groupings, for the sites that arm and disarm in one place. */
#define TV_TEST_ALARM_ARM(handler, secs)                                      \
    do { TV_TEST_ALARM_HANDLER(handler); TV_TEST_ALARM_SET(secs); } while (0)

#define TV_TEST_ALARM_CANCEL()                                                \
    do { TV_TEST_ALARM_SET(0); TV_TEST_ALARM_RESTORE(); } while (0)

#endif /* TV_TEST_WATCHDOG_H */
