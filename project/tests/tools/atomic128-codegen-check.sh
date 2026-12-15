#!/usr/bin/env bash
# atomic128-codegen-check.sh — the 128-bit atomic load and store on x86-64 must
# each be ONE 16-byte instruction in the generated code, whatever the compiler
# and -march. Compiles three shapes that made GCC and Clang split them into two
# 8-byte accesses (a load compared against two registers, a store of two
# registers, a load of the low half only) against the tree's tv_atomic128.h and
# fails on any scalar access to the operand inside those functions.
#
# Usage: bash tests/tools/atomic128-codegen-check.sh
# Env:   ATOMIC128_DIR (default src/vm) — the directory holding tv_atomic128.h,
#        so a different header can be checked; CCS (default "gcc clang") — the
#        compilers to try, missing ones are skipped; at least one must exist.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HDR="${ATOMIC128_DIR:-$ROOT/src/vm}"
[ -f "$HDR/tv_atomic128.h" ] || { echo "atomic128-codegen-check: no tv_atomic128.h in $HDR"; exit 2; }
case "$(uname -m)" in x86_64|amd64) ;; *) echo "atomic128-codegen-check: x86-64 only, skipped"; exit 0;; esac

WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT
cat > "$WORK/probe.c" <<'PROBE'
#include <stdint.h>
#include <stdbool.h>
#include "tv_atomic128.h"
bool probe_eq(tv_atomic128_t* p, tv_u128 x) { return tv_u128_eq(tv_a128_load(p), x); }
uint64_t probe_lo(tv_atomic128_t* p) { return tv_u128_lo(tv_a128_load(p)); }
void probe_st(tv_atomic128_t* p, uint64_t lo, uint64_t hi) { tv_a128_store(p, tv_u128_make(lo, hi)); }
PROBE

fail=0; ran=0
for cc in ${CCS:-gcc clang}; do
    command -v "$cc" >/dev/null || continue
    for flags in "-mavx" "-march=x86-64-v3" "-march=native"; do
        ran=$((ran+1))
        if ! "$cc" -O3 $flags -S -o "$WORK/probe.s" -I "$HDR" "$WORK/probe.c" 2>"$WORK/err"; then
            echo "FAIL $cc $flags: does not compile"; sed 's/^/    /' "$WORK/err" | head -5; fail=1; continue
        fi
        # Per function: any 8-byte access to the operand pointer is a split.
        bad=$(awk '/^probe_(eq|lo|st):/{f=$1} /^[a-z_]+:/&&!/^probe_/{f=""} f&&/\(%rdi\)/&&!/vmovdqa|cmpxchg16b/{print f" "$0}' "$WORK/probe.s")
        wide=$(awk '/^probe_(eq|lo|st):/{f=$1} /^[a-z_]+:/&&!/^probe_/{f=""} f&&/vmovdqa.*\(%rdi\)/{c[f]++} END{for(k in c)n++; print n+0}' "$WORK/probe.s")
        if [ -n "$bad" ] || [ "$wide" != 3 ]; then
            echo "FAIL $cc $flags: split or missing 16-byte access"
            [ -n "$bad" ] && echo "$bad" | sed 's/^/    /'
            [ "$wide" != 3 ] && echo "    functions with a 16-byte access: $wide of 3"
            fail=1
        else
            echo "ok   $cc $flags: one 16-byte load/store per function"
        fi
    done
done
[ "$ran" -gt 0 ] || { echo "atomic128-codegen-check: none of '${CCS:-gcc clang}' found"; exit 2; }
exit $fail
