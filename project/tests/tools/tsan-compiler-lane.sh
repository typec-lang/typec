#!/usr/bin/env bash
# tests/tools/tsan-compiler-lane.sh — ThreadSanitizer over the COMPILER.
#
# tsan-lane.sh covers the VM's concurrency set. Nothing covered typec itself, even
# though it is the other multi-threaded half: the checker runs one job per decl
# (tc_check_module_mt) and codegen lowers one job per decl (cg_lower_toplevel).
# THRD_SAN instruments both halves, so this lane and tsan-lane.sh share one build.
#
# What that cost: two independent locks over one arena bump pointer — the sem
# interner's and the mono registry's — handed two threads the SAME address, so a
# mangled instantiation name overwrote an interned tc_sem and a class field was
# emitted as `struct` where it was `array`. Silent miscompilation, about 1 run in
# 400. mt-check passed 262/262 the whole time, because one run per program cannot
# see a rare race. TSan named it on the second run.
#
# Needs the TSAN build:
#   cmake -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHRD_SAN=ON
#   cmake --build build-tsan -j"$(nproc)"
# This script builds nothing; it refuses to run without the binary.
#
# Contract: zero ThreadSanitizer reports. Any report → non-zero exit, with the
# offending compile's full stderr preserved in the warnings log.
#
# Env:  TYPEC (default build-tsan/bin/typec) · N (programs to compile, default 120)
#       TYPECDEV (default: typec-dev beside TYPEC) · CHECKER (default tests/checker)
#
# Phase 2 runs the conformance runner (`typec-dev test tests/checker -v`) under TSan, twice.
# It is the compiler's OTHER multi-threaded entry: one load_program per file from every pool
# thread, which is not the shape a single compile ever takes. Phase 1 was CLEAN over 200
# programs while this command produced 17-30 races per run and once aborted glibc.
#       LAYERED_ROOT · OUT (default tests/layered/results-tsan-compiler.tsv)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TYPEC="${TYPEC:-$ROOT/build-tsan/bin/typec}"
N="${N:-120}"
LAYERED_ROOT="${LAYERED_ROOT:-$ROOT/tests/layered/corpus}"
OUT="${OUT:-$ROOT/tests/layered/results-tsan-compiler.tsv}"
WARN_LOG="${OUT%.tsv}-warnings.log"
mkdir -p "$(dirname "$OUT")"

fail() { echo "tsan-compiler-lane: $*" >&2; exit 2; }

[ -x "$TYPEC" ] || fail "no compiler at $TYPEC — build a -DTHRD_SAN=ON tree first (see header)"

# The probe reads the binary, not its behaviour: an uninstrumented typec compiles
# everything happily and reports zero races forever, which is precisely the green
# line this lane exists to stop being fake.
#
# Two ways to be instrumented, and this must accept both: gcc/clang link libtsan
# dynamically by default (ldd), and -static-libtsan leaves the __tsan_* entry
# points defined in the image instead. Grepping the binary for the STRING
# "ThreadSanitizer" finds neither — that text lives inside libtsan.
tsan_instrumented() {
    ldd "$1" 2>/dev/null | grep -q 'libtsan' && return 0
    nm -u "$1" 2>/dev/null | grep -q '__tsan_' && return 0
    nm    "$1" 2>/dev/null | grep -q '__tsan_' && return 0
    return 1
}
tsan_instrumented "$TYPEC" || fail "$TYPEC is not ThreadSanitizer-instrumented — it cannot report a race"

# Prefer the BIGGEST programs: lowering stays serial below MT_MIN_PARALLEL_JOBS
# (16 jobs), so small programs exercise no concurrency at all and would pad the
# run with compiles that could never fail.
progs=()
while IFS= read -r _p; do progs+=("$_p"); done < <(find "$LAYERED_ROOT/layer2" "$LAYERED_ROOT/layer3" \
    -mindepth 1 -maxdepth 1 -type d 2>/dev/null \
    | while read -r d; do
        [ -f "$d/src/main.tc" ] || continue
        printf '%s\t%s\n' "$(cat "$d"/src/*.tc 2>/dev/null | wc -l)" "$d"
      done | sort -rn | head -n "$N" | cut -f2)

[ "${#progs[@]}" -gt 0 ] || fail "no programs found under $LAYERED_ROOT — nothing to check"

: > "$OUT"; : > "$WARN_LOG"
export TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=0:exitcode=0}"

total_warn=0; ran=0; failed_compiles=0
printf "%-46s %9s %8s\n" PROGRAM RACES EXIT
for d in "${progs[@]}"; do
    tag="$(basename "$d")"
    err="$(mktemp)"
    "$TYPEC" -c "$d/src/main.tc" -o /dev/null >/dev/null 2>"$err"; rc=$?
    w=$(grep -c "WARNING: ThreadSanitizer" "$err" || true)
    if [ "$w" -gt 0 ]; then
        total_warn=$((total_warn + w))
        { echo "════ $tag (rc=$rc)"; cat "$err"; } >> "$WARN_LOG"
    fi
    # A compile that fails under TSan but not otherwise is itself a finding; a
    # program the compiler legitimately rejects would have failed the layered
    # lane first, so it never reaches this list.
    [ "$rc" -ne 0 ] && failed_compiles=$((failed_compiles + 1))
    ran=$((ran + 1))
    printf "%-46s %9d %8d\n" "${tag:0:45}" "$w" "$rc"
    printf "%s\t%d\t%d\n" "$tag" "$w" "$rc" >> "$OUT"
    rm -f "$err"
done

# Reused impls are the one place two lowering jobs walk the same AST; the corpus above
# has none large enough to go parallel, so tests/tools/tsan-compiler/ supplies them.
fixtures=0
for f in "$ROOT"/tests/tools/tsan-compiler/*.tc; do
    [ -f "$f" ] || fail "no fixtures under tests/tools/tsan-compiler"
    tag="$(basename "$f" .tc)"
    for pass in 1 2 3 4 5 6 7 8; do
        err="$(mktemp)"
        "$TYPEC" -c "$f" -o /dev/null >/dev/null 2>"$err"; rc=$?
        w=$(grep -c "WARNING: ThreadSanitizer" "$err" || true)
        if [ "$w" -gt 0 ]; then
            total_warn=$((total_warn + w))
            { echo "════ $tag pass $pass (rc=$rc)"; cat "$err"; } >> "$WARN_LOG"
        fi
        [ "$rc" -ne 0 ] && failed_compiles=$((failed_compiles + 1))
        fixtures=$((fixtures + 1))
        printf "%-46s %9d %8d\n" "fixture:${tag:0:30} pass$pass" "$w" "$rc"
        printf "%s\t%d\t%d\n" "fixture-$tag-$pass" "$w" "$rc" >> "$OUT"
        rm -f "$err"
    done
done
[ "$fixtures" -gt 0 ] || fail "no fixture compiled"

echo "----"
if [ "$ran" -eq 0 ]; then echo "tsan-compiler-lane: ran nothing" >&2; exit 2; fi

# ---- phase 2: the conformance runner, the loader entered from every pool thread ----
TYPECDEV="${TYPECDEV:-$(dirname "$TYPEC")/typec-dev}"
CHECKER="${CHECKER:-$ROOT/tests/checker}"
[ -x "$TYPECDEV" ] || fail "no typec-dev at $TYPECDEV (built with the TSAN tree)"
[ -d "$CHECKER" ] || fail "no conformance suite at $CHECKER"
conform_warn=0
for pass in 1 2; do
    err="$(mktemp)"
    "$TYPECDEV" test "$CHECKER" -v >"$err" 2>&1; rc=$?     # the file count is on stdout, the races on stderr: keep both
    w=$(grep -c "WARNING: ThreadSanitizer" "$err" || true)
    files=$(grep -m1 -o 'files: *[0-9]*' "$err" || true)
    if [ "$w" -gt 0 ]; then conform_warn=$((conform_warn + w)); { echo "════ conformance pass $pass (rc=$rc)"; cat "$err"; } >> "$WARN_LOG"; fi
    [ -n "$files" ] || { rm -f "$err"; fail "conformance pass $pass produced no file count -- the runner did not run"; }
    printf "%-46s %9d %8d\n" "conformance:$(basename "$CHECKER") pass$pass ($files)" "$w" "$rc"
    printf "%s\t%d\t%d\n" "conformance-pass$pass" "$w" "$rc" >> "$OUT"
    rm -f "$err"
done
total_warn=$((total_warn + conform_warn))
echo "----"
if [ "$total_warn" -eq 0 ] && [ "$failed_compiles" -eq 0 ]; then
    echo "tsan-compiler-lane: CLEAN — $ran programs, zero reports → $OUT"
    exit 0
fi
[ "$total_warn" -gt 0 ] && echo "tsan-compiler-lane: $total_warn ThreadSanitizer report(s) — see $WARN_LOG" >&2
[ "$failed_compiles" -gt 0 ] && echo "tsan-compiler-lane: $failed_compiles compile(s) exited non-zero" >&2
exit 1
