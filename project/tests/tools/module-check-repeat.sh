#!/usr/bin/env bash
# Runs `typec --check` on multi-file modules many times: every run must give the same exit code
# and print the same output. Module loading parses a frontier of files in parallel; a lazily
# initialized shared value read from those threads once made the stdlib root vanish in some
# runs, and messages printed from the jobs came out in thread order.
#   BUILD_DIR=project/build/bin REPEAT=50 tests/tools/module-check-repeat.sh
set -u
here=$(cd "$(dirname "$0")/.." && pwd)
typec=${BUILD_DIR:-$here/../build/bin}/typec
n=${REPEAT:-50}
[ "$n" -ge 1 ] 2>/dev/null || { echo "module-check-repeat: REPEAT must be at least 1"; exit 2; }
targets=${FILE:-"$here/layered/corpus/layer3/lanzer_worker_pool/src/pool.tc $here/tools/module-repeat/root.tc"}
status=0
for file in $targets; do
    first=""; firstrc=""; differ=0; last=""
    for i in $(seq 1 "$n"); do
        out=$(timeout 60 "$typec" --check "$file" 2>&1); rc=$?
        if [ -z "$firstrc" ]; then first=$out; firstrc=$rc
        elif [ "$out" != "$first" ] || [ "$rc" != "$firstrc" ]; then differ=$((differ+1)); last=$out; fi
    done
    case "$file" in
        */module-repeat/root.tc) want=65 ;;
        *) want=0 ;;
    esac
    if [ "$firstrc" != "$want" ] || [ "$differ" -ne 0 ]; then
        echo "module-check-repeat: $file: first run exit $firstrc (wanted $want), $differ/$n later runs differ"
        echo "${last:-$first}" | head -3
        status=1
    else
        echo "module-check-repeat: $n/$n runs agree on $file (exit $firstrc)"
    fi
done
exit $status
