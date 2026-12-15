/**
 * tc_lenient.c - Hit counting for the TC_LENIENT sites (only under -DTC_LENIENT_COUNT).
 *
 * The whole translation unit is empty in a normal build. See tc_lenient.h for why the sites are
 * marked at all.
 */

#include "tc_lenient.h"

#ifdef TC_LENIENT_COUNT

#include "tc_sync.h"
#include <stdlib.h>
#include <string.h>

/* Sites are static program points, so the table is tiny and a linear scan is the right shape —
 * there is no growth path to design for. If this ever trips, the inventory has grown far past
 * the point where the ratchet should have caught it. */
#define TC_LENIENT_MAX_SITES 256

typedef struct {
    const char *file;
    int         line;
    const char *why;
    unsigned long long hits;
} lenient_site;

static lenient_site g_sites[TC_LENIENT_MAX_SITES];
static int          g_nsites;
static int          g_overflow;

/* The lock is initialised STATICALLY rather than on first hit. Lazy init here would be a race the
 * counter cannot win: parse, check and lowering all run in parallel, so two threads can reach the
 * first hit together and both call tc_mutex_init on the same mutex, which is undefined. There is
 * no "first" to hook, and this instrument is not worth a once-flag. */
#if defined(_WIN32)
static tc_mutex g_lock;                  /* CRITICAL_SECTION has no static initialiser… */
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK boot_lock(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; tc_mutex_init(&g_lock); return TRUE; }
#  define LENIENT_LOCK()   do { InitOnceExecuteOnce(&g_once, boot_lock, NULL, NULL); tc_mutex_lock(&g_lock); } while (0)
#else
static tc_mutex g_lock = PTHREAD_MUTEX_INITIALIZER;   /* …pthreads does, so no init call at all */
#  define LENIENT_LOCK()   tc_mutex_lock(&g_lock)
#endif

/* The compiler is multi-threaded (parse, check and lowering all run in parallel), so this counts
 * under a lock rather than pretending a `++` is atomic. It is a debug-build instrument; the cost
 * is irrelevant next to being wrong about which sites are load-bearing. */
static void report_at_exit(void) {
    if (getenv("TYPEC_LENIENT_REPORT")) tc_lenient_report(stderr);
}

void tc_lenient_hit(const char *file, int line, const char *why) {
    LENIENT_LOCK();
    if (!g_nsites) atexit(report_at_exit);   /* under the lock, so exactly one registration */
    for (int i = 0; i < g_nsites; i++) {
        /* __FILE__ is one constant per translation unit, so the pointer compare hits almost
         * always; strcmp is the fallback for the same file seen through two literals. */
        if (g_sites[i].line == line && (g_sites[i].file == file || strcmp(g_sites[i].file, file) == 0)) {
            g_sites[i].hits++;
            tc_mutex_unlock(&g_lock);
            return;
        }
    }
    if (g_nsites < TC_LENIENT_MAX_SITES) {
        g_sites[g_nsites].file = file;
        g_sites[g_nsites].line = line;
        g_sites[g_nsites].why  = why;
        g_sites[g_nsites].hits = 1;
        g_nsites++;
    } else {
        g_overflow = 1;                  /* degrade LOUDLY — the report says so */
    }
    tc_mutex_unlock(&g_lock);
}

void tc_lenient_report(FILE *out) {
    if (!out) out = stderr;
    fprintf(out, "\n=== TC_LENIENT sites hit (%d) ===\n", g_nsites);
    for (int i = 0; i < g_nsites; i++)
        fprintf(out, "  %-28s:%-5d %12llu  %s\n",
                g_sites[i].file, g_sites[i].line, g_sites[i].hits, g_sites[i].why ? g_sites[i].why : "");
    if (g_overflow)
        fprintf(out, "  WARNING: more than %d distinct sites — the table overflowed and the\n"
                     "           counts above are incomplete.\n", TC_LENIENT_MAX_SITES);
    fprintf(out, "A site with ZERO hits across the full battery is not load-bearing: delete it.\n");
}

#endif /* TC_LENIENT_COUNT */
