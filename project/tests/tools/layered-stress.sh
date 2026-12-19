#!/usr/bin/env bash
# layered-stress.sh — the layered corpus on the sanitizer VM with a collection
# FORCED on every allocation. This is the acceptance lane for GC-liveness
# emission: a register or slot the compiler fails to root survives ordinary
# timing but dies here deterministically. It found the FFI-handle, foreach-
# tuple, and class-attr-literal emission holes the day it first ran.
#
# Needs the sanitizer build:  cmake -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DADDR_SAN=ON
# Run for any change to codegen/emission, the GC, or the process layer.
# Big layer3 programs are slow under forced GC — the default 1800s timeout
# is LOAD-BEARING (x86 measured >15 min on the largest), not hung.
# Results go to a lane-specific file so running both lanes back-to-back
# never overwrites the attribution of a failure to its lane.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
export TYPEV="${TYPEV:-$ROOT/build-asan/bin/typev}"
export TV_NO_ASM="${TV_NO_ASM:-1}"
export TV_GC_STRESS="${TV_GC_STRESS:-1}"
export ASAN_OPTIONS="${ASAN_OPTIONS:-handle_segv=0:allow_user_segv_handler=1:detect_leaks=0:abort_on_error=1}"
export TIMEOUT="${TIMEOUT:-1800}"
export OUT="${OUT:-$ROOT/tests/layered/results-stress.tsv}"
[ -x "$TYPEV" ] || { echo "layered-stress: no sanitizer VM at $TYPEV (build build-asan first)" >&2; exit 2; }
source "$ROOT/tests/tools/vm-diagnostics.sh"
gc_stress_available "$TYPEV" "$TV_GC_STRESS" || exit 2
exec bash "$ROOT/tests/tools/layered-suite.sh" "$@"
