#!/usr/bin/env bash
# mem-ownership.sh — the per-decl check-job arenas must have an OWNER that releases them.
#
# tc_check_module_mt allocates one arena per top-level decl. They have to outlive the merge
# (trec display strings point into them and trecs are copied shallowly), so they cannot simply be
# freed at the end of the merge — but for a long time they were not freed at ALL: reachable yet
# ownerless. Harmless for a batch compiler that exits; ~175 MB per pass for anything that
# re-checks in a loop. They are now owned by the parent tc_check and released in tc_check_dispose.
#
# This asserts the OBSERVABLE consequence: after a check pass, the blocks still live at exit are
# a handful (the module arenas), not one per decl. Regressing the ownership sends the count back
# up, which no unit test would notice.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TYPEC="${TYPEC:-$ROOT/build/bin/typec}"
TYPECDEV="${TYPECDEV:-$(dirname "$TYPEC")/typec-dev}"
# The workload is the largest single program in the tree — many top-level decls, so many
# per-decl check jobs, in one process. LIMIT is calibrated against it: 1 block observed with
# ownership working; an ownerless regression scales with the decl count, so dozens here and
# thousands on anything real. Re-measure LIMIT if you change PROG.
PROG="${PROG:-$ROOT/tests/layered/corpus/layer2/parse_full_mix_config_lang/src/main.tc}"
LIMIT="${LIMIT:-8}"

[ -f "$PROG" ]     || { echo "mem-ownership: no program at $PROG" >&2; exit 2; }
[ -x "$TYPECDEV" ] || { echo "mem-ownership: no typec-dev at $TYPECDEV" >&2; exit 2; }
line=$(TYPEC_MEM=1 "$TYPECDEV" check "$PROG" 2>&1 | grep "still live at exit")
[ -n "$line" ] || { echo "mem-ownership: FAIL — no [mem] line; is TYPEC_MEM still wired up?"; exit 1; }
blocks=$(printf '%s' "$line" | sed -n 's/.* in \([0-9]*\) blocks.*/\1/p')
echo "mem-ownership: $line"
if [ -z "$blocks" ] || [ "$blocks" -gt "$LIMIT" ]; then
    echo "mem-ownership: FAIL — $blocks blocks still live, limit $LIMIT."
    echo "  The per-decl check-job arenas are probably ownerless again."
    exit 1
fi
echo "mem-ownership: OK ($blocks blocks <= $LIMIT)"

# The parallel check must leave nothing behind on its pool threads either: with an ASan
# build at hand, LeakSanitizer must stay silent on a clean program and on a program whose
# diagnostics carry an explanation chain.
ASAN_TYPEC="${ASAN_TYPEC:-$ROOT/build-asan/bin/typec}"
if [ -x "$ASAN_TYPEC" ]; then
    for p in "$PROG" "$ROOT/tests/checker/global-const-import-alias.tc"; do
        if ASAN_OPTIONS=detect_leaks=1 "$ASAN_TYPEC" --check "$p" 2>&1 | grep -q "LeakSanitizer"; then
            echo "mem-ownership: FAIL — LeakSanitizer report from typec --check $p"
            exit 1
        fi
    done
    echo "mem-ownership: OK (typec --check leaves no leak under ASan)"
else
    echo "mem-ownership: no ASan typec at $ASAN_TYPEC; leak sweep skipped"
fi
