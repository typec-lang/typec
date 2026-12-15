#!/usr/bin/env bash
# layered-barrier.sh — the layered corpus on the sanitizer VM with the ASM
# interpreter ENABLED and GC pacing left NORMAL. This is the acceptance lane
# for the incremental write barrier.
#
# Why it exists: no other lane executes that barrier at all.
#   - layered-stress forces a collection per allocation, which drives every
#     cycle to completion inside tv_gc_alloc. The mutator therefore only ever
#     runs at state == PAUSE, where the SATB arm (MARK-gated) and the
#     sweep arm (SWEEP-gated) are both unreachable. It also sets TV_NO_ASM=1.
#   - the thread sanitizer cannot see DynASM-emitted code.
#   - layered-suite runs the barrier constantly, but on a release VM: no
#     sanitizer, no heap verifier, and an oracle of "exit 0".
# Measured with a throwaway counter build, same VM, same program:
#   gc-heavy program, forced-GC config : cannot finish in 90s
#   gc-heavy program, this config      : 239,545 barrier calls, ALL in the SWEEP arm
#   short program, either config       : 0 arm executions (a program that never
#                                        leaves PAUSE exercises nothing either way)
# The lane's coverage therefore comes from the corpus's longer, allocation-heavy
# programs; the short ones cost little and contribute little.
#
# So this lane is the only corpus-scale configuration that puts a live mutator
# inside a MARK/SWEEP window with ASan and the heap verifier watching. Run it
# for any change to the write barrier, the mark phase, or the sweep phase.
#
# Needs the sanitizer build:  cmake -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DADDR_SAN=ON
# Normal pacing means normal speed: far cheaper than layered-stress (measured
# ~50x fewer instructions on the same program), so the default timeout is the
# ordinary one rather than the forced-GC lane's 1800s.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
export TYPEV="${TYPEV:-$ROOT/build-asan/bin/typev}"
# TV_NO_ASM deliberately unset: the ASM interpreter is the point of this lane.
# TV_GC_STRESS deliberately unset: forced GC is what hides the barrier.
export ASAN_OPTIONS="${ASAN_OPTIONS:-handle_segv=0:allow_user_segv_handler=1:detect_leaks=0:abort_on_error=1}"
export TIMEOUT="${TIMEOUT:-120}"
export OUT="${OUT:-$ROOT/tests/layered/results-barrier.tsv}"
[ -x "$TYPEV" ] || { echo "layered-barrier: no sanitizer VM at $TYPEV (build build-asan first)" >&2; exit 2; }
if [ -n "${TV_NO_ASM:-}" ] || [ -n "${TV_GC_STRESS:-}" ]; then
  echo "layered-barrier: TV_NO_ASM/TV_GC_STRESS are set in the environment — this lane exists to run WITHOUT them; unset them or run a different lane" >&2
  exit 2
fi
exec bash "$ROOT/tests/tools/layered-suite.sh" "$@"
