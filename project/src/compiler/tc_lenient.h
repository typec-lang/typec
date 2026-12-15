/**
 * tc_lenient.h - Naming the places where a predicate accepts because it CANNOT DECIDE.
 *
 * The rule this exists to enforce: a predicate that answers "is this allowed?" must never turn
 * *I don't know* into *yes*. Where one still does — because inference is incomplete and the
 * alternative today would be a false positive — the site is MARKED, so the set is greppable,
 * countable, and ratcheted rather than growing quietly.
 *
 * This is the sibling of the rule for bounded buffers ("grow or report"). That one is about
 * CAPACITY running out in silence; this one is about KNOWLEDGE running out in silence. The
 * failure signature is identical — the compiler proceeds as though nothing happened — and the
 * cost is the same: `assignable_to_nominal` accepted every nominal against a generic interface
 * "rather than false-positive", and one of the programs it waved through reached a SIGSEGV.
 *
 * Two builds:
 *   default              TC_LENIENT(why) compiles to nothing. Zero cost, still greppable.
 *   -DTC_LENIENT_COUNT   each site counts its hits; set TYPEC_LENIENT_REPORT=1 to dump them at
 *                        exit. Run the battery that way and the inventory becomes a work queue:
 *                        a site with ZERO hits across e2e + layered + stress + self-host is not
 *                        load-bearing and can go today; one with 40,000 needs a plan first.
 *
 * `why` is a short reason, not a sentence — it is read in a grep, and it is what tells the next
 * reader whether the site is a genuine undecidable or a TODO wearing a comment.
 */

#ifndef TC_LENIENT_H
#define TC_LENIENT_H

#include <stdio.h>

#ifdef TC_LENIENT_COUNT

void tc_lenient_hit(const char *file, int line, const char *why);
void tc_lenient_report(FILE *out);
#define TC_LENIENT(why) tc_lenient_hit(__FILE__, __LINE__, (why))

#else

#define TC_LENIENT(why) ((void)0)
static inline void tc_lenient_report(FILE *out) { (void)out; }

#endif

#endif /* TC_LENIENT_H */
